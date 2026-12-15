#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "api/HyprwinApi.h"
#include "core/Config.hpp"
#include "core/DwindleLayout.hpp"
#include "core/Layout.hpp"
#include "core/MasterLayout.hpp"
#include "ipc/IpcServer.hpp"
#include "platform/win32/ShellWindows.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace {

constexpr wchar_t  kWindowClass[] = L"HyprwinMessageWindow";
constexpr wchar_t  kBarWindowClass[] = L"HyprwinBarWindow"; // keep in sync with hyprwin/src/bar/hyprbar.cpp
constexpr wchar_t  kWsPropName[]     = L"HyprwinWorkspace"; // kernel property surviving restarts/crashes
constexpr UINT     kMsgDispatch   = WM_APP + 2;
constexpr UINT     kMsgOption     = WM_APP + 3;
constexpr UINT     kMsgTray       = WM_APP + 4;
constexpr UINT_PTR kRetileTimer   = 1;
constexpr UINT     kRetileDelayMs = 50;
constexpr UINT_PTR kConfigTimer   = 2;
constexpr UINT     kConfigPollMs  = 1000;
constexpr UINT_PTR kAnimTimer     = 3;
constexpr UINT     kAnimMs        = 16;
constexpr UINT_PTR kShiftTimer    = 4;
constexpr UINT     kShiftPollMs   = 24;

enum HotkeyId : int {
    HK_QUIT = 1,
    HK_TOGGLE_TILING,
    HK_FOCUS_NEXT,
    HK_FOCUS_PREV,
    HK_CYCLE_LAYOUT,
    HK_SHELL,
    HK_RESIZE_SHRINK,
    HK_RESIZE_GROW,
    HK_MASTER_INC,
    HK_MASTER_DEC,
    HK_WORKSPACE_BASE     = 100, // + 1..9
    HK_MOVE_WORKSPACE_BASE = 200, // + 1..9
};

enum class Command : WPARAM {
    Quit,
    ToggleTiling,
    FocusNext,
    FocusPrev,
    LayoutDwindle,
    LayoutMaster,
    LayoutMonocle,
    LayoutCycle,
    WorkspaceSwitch,
    WorkspaceMove,
    WorkspaceSwitchAt, // lParam packs the screen point (MAKELPARAM), index in wParam high word
};

// Runtime-changeable options; values travel in the LPARAM of kMsgOption.
enum class Option : WPARAM {
    GapsIn,
    GapsOut,
    Tiling,
    Layout,
    MasterRatio, // permille
    MasterCount,
    Workspace,
};

// Per-monitor state. Every monitor has its own active workspace and one
// layout tree per workspace.
struct MonitorWorkspaceState {
    int                                                           activeWorkspace = 1;
    std::unordered_map<int, std::unique_ptr<hw::layout::ILayout>> layouts;
};

HWND                                                        g_messageWindow = nullptr;
hw::Config                                                  g_config;
bool                                                        g_tiling = true;
std::unordered_map<HMONITOR, MonitorWorkspaceState>         g_monitorStates;
std::unordered_map<std::uintmax_t, std::pair<HMONITOR, int>> g_windowWorkspace;
std::unordered_set<std::uintmax_t>                           g_hiddenByWorkspace;
std::vector<RECT>                                            g_barRects;
bool                                                        g_launchedBar = false;
std::unordered_map<std::uintmax_t, RECT>                     g_originalPlacement;
std::uintmax_t                                              g_focused       = 0;

struct WindowAnim {
    hw::layout::Rect from{};
    hw::layout::Rect to{};
    ULONGLONG        startMs = 0;
    ULONGLONG        durMs   = 170;
};

std::unordered_map<std::uintmax_t, WindowAnim> g_windowAnims;
bool                                           g_animTimerActive = false;
bool                                           g_inAnimStep      = false;

// Shift + cursor smart resize / swap state
bool           g_shiftResizing = false;
std::uintmax_t g_shiftDragWin  = 0;
POINT          g_lastShiftPt{-1, -1};
bool                                                        g_retilePending = false;
std::filesystem::file_time_type                              g_configWriteTime{};
UINT                                                        g_taskbarCreatedMessage = 0;
NOTIFYICONDATAW                                             g_trayIcon{};
bool                                                        g_trayAdded = false;

// Per-monitor view published for the IPC thread: the bar asks for the
// workspace and layout of the monitor it sits on, not the focused one.
struct MonitorSnapshot {
    RECT        rect{};
    int         workspace = 1;
    std::string layout    = "dwindle";
};

// Options snapshot readable from the IPC thread. The main thread publishes;
// the IPC thread only reads. Mutations are always posted to the main thread.
struct OptionsSnapshot {
    int                        gapsIn      = 8;
    int                        gapsOut     = 16;
    bool                       tiling      = true;
    int                        workspace   = 1;
    std::string                layout      = "dwindle";
    float                      masterRatio = 0.6f;
    int                        masterCount = 1;
    bool                       barEnabled  = true;
    std::string                barEdge     = "top";
    int                        barSize     = 30;
    bool                       shellHideTaskbar = false;
    bool                       shellHideDesktop = false;
    std::vector<MonitorSnapshot> monitors;
};

std::mutex      g_optionsMutex;
OptionsSnapshot g_options;

hw::layout::WindowId toId(HWND hwnd) {
    return reinterpret_cast<std::uintmax_t>(hwnd);
}

HWND toHwnd(hw::layout::WindowId id) {
    return reinterpret_cast<HWND>(id);
}

std::string toNarrow(const std::wstring& text) {
    if (text.empty())
        return {};

    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::string processName(HWND hwnd) {
    DWORD processId = 0;
    GetWindowThreadProcessId(hwnd, &processId);
    if (!processId)
        return {};

    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process)
        return {};

    wchar_t     path[MAX_PATH]{};
    DWORD       size = MAX_PATH;
    std::string name;
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
        const std::wstring full(path, size);
        const auto         slash = full.find_last_of(L"\\/");
        name = toNarrow(slash == std::wstring::npos ? full : full.substr(slash + 1));
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    }

    CloseHandle(process);
    return name;
}

bool isProcessSkipped(HWND hwnd) {
    if (g_config.skipProcesses.empty())
        return false;

    const std::string name = processName(hwnd);
    return std::find(g_config.skipProcesses.begin(), g_config.skipProcesses.end(), name) != g_config.skipProcesses.end();
}

// Detects exclusive or borderless fullscreen apps and games so Hyprwin never
// tiles, resizes, or decorates them. Standard maximized desktop windows
// (WS_CAPTION + IsZoomed) are NOT treated as fullscreen games.
bool isFullscreenWindow(HWND hwnd) {
    if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd))
        return false;
    if (hwnd == GetShellWindow() || hwnd == GetDesktopWindow())
        return false;

    wchar_t cls[64]{};
    GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls)));
    static const wchar_t* const kIgnore[] = {
        L"Progman", L"WorkerW", kBarWindowClass, L"HyprwinShellWindow", L"HyprwinSearchWindow",
        L"HyprwinDockWindow", L"HyprwinControlCenterWindow", L"HyprwinAppLauncherWindow",
        L"HyprwinDesktopDrawerWindow", L"HyprwinMusicPopupWindow", L"HyprwinTrayPopupWindow",
        L"HyprwinGuideCardWindow", L"HyprwinClockWindow",
    };
    for (const wchar_t* ign : kIgnore) {
        if (lstrcmpW(cls, ign) == 0)
            return false;
    }

    RECT wr{};
    if (!GetWindowRect(hwnd, &wr))
        return false;

    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO    mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor, &mi))
        return false;

    const RECT& m = mi.rcMonitor;
    const bool  coversMonitor = wr.left <= m.left + 2 && wr.top <= m.top + 2 && wr.right >= m.right - 2 && wr.bottom >= m.bottom - 2;
    if (!coversMonitor)
        return false;

    const LONG_PTR style      = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const bool     hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool     borderless = !hasCaption || (style & WS_POPUP) != 0;
    if (IsZoomed(hwnd) && hasCaption && !borderless)
        return false;
    return borderless;
}

bool isRunningFullscreenGame() {
    // Only pause tiling globally for true exclusive D3D/Vulkan fullscreen games.
    // Do NOT check QUNS_BUSY (state 2): Windows reports QUNS_BUSY whenever the
    // taskbar is hidden with a maximized app, Focus Assist is active, or any
    // app covers a monitor — which would freeze tiling across the whole system.
    // Borderless fullscreen games are already handled per-monitor by isFullscreenWindow().
    QUERY_USER_NOTIFICATION_STATE state{};
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN)
            return true;
    }
    return false;
}

// Structural filter: could this window be managed at all? Visibility and
// minimization are handled separately so workspace-hidden windows stay tracked.
bool isCandidate(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd))
        return false;

    if (hwnd == g_messageWindow || hwnd == GetShellWindow())
        return false;

    const LONG_PTR style   = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

    if (style & WS_CHILD)
        return false;
    if (!(style & (WS_CAPTION | WS_THICKFRAME)))
        return false;
    if (exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE))
        return false;

    const HWND owner = GetWindow(hwnd, GW_OWNER);
    if (owner && !(exStyle & WS_EX_APPWINDOW))
        return false;

    if (GetWindowTextLengthW(hwnd) == 0)
        return false;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
        return false;

    if (isProcessSkipped(hwnd))
        return false;

    if (isFullscreenWindow(hwnd))
        return false;

    return true;
}

bool isTileable(HWND hwnd) {
    return isCandidate(hwnd) && IsWindowVisible(hwnd) && !IsIconic(hwnd);
}

bool hasActiveWindow() {
    const HWND foreground = GetForegroundWindow();
    return foreground && IsWindowVisible(foreground) && isCandidate(foreground);
}

BOOL CALLBACK enumCandidateProc(HWND hwnd, LPARAM data) {
    auto& windows = *reinterpret_cast<std::vector<HWND>*>(data);
    if (isCandidate(hwnd))
        windows.push_back(hwnd);
    return TRUE;
}

std::vector<HWND> enumerateCandidates() {
    std::vector<HWND> windows;
    EnumWindows(enumCandidateProc, reinterpret_cast<LPARAM>(&windows));
    return windows;
}

HMONITOR targetMonitor() {
    if (g_focused) {
        const HWND hwnd = toHwnd(g_focused);
        if (IsWindow(hwnd))
            return MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    }
    return MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY);
}

void moveVisible(HWND hwnd, const hw::layout::Rect& target) {
    RECT frame{};
    if (!GetWindowRect(hwnd, &frame))
        return;

    RECT visible = frame;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &visible, sizeof(visible))))
        visible = frame;

    const int borderLeft   = visible.left - frame.left;
    const int borderTop    = visible.top - frame.top;
    const int borderWidth  = (frame.right - frame.left) - (visible.right - visible.left);
    const int borderHeight = (frame.bottom - frame.top) - (visible.bottom - visible.top);

    // Respect minimum usable window size so narrow splits never break app UI.
    int desiredW = std::max(260, target.w) + borderWidth;
    int desiredH = std::max(160, target.h) + borderHeight;
    MINMAXINFO mmi{};
    if (SendMessageTimeoutW(hwnd, WM_GETMINMAXINFO, 0, reinterpret_cast<LPARAM>(&mmi), SMTO_ABORTIFHUNG, 25, nullptr)) {
        if (mmi.ptMinTrackSize.x > 0 && mmi.ptMinTrackSize.x < 1200)
            desiredW = std::max(desiredW, static_cast<int>(mmi.ptMinTrackSize.x));
        if (mmi.ptMinTrackSize.y > 0 && mmi.ptMinTrackSize.y < 900)
            desiredH = std::max(desiredH, static_cast<int>(mmi.ptMinTrackSize.y));
    }

    SetWindowPos(hwnd, nullptr, target.x - borderLeft, target.y - borderTop, desiredW, desiredH,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

COLORREF toColorRef(std::uint32_t color) {
    return RGB((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
}

COLORREF inactiveBorderColor() {
    const auto mix = [](int a, int b) { return (a * 82 + b * 18) / 100; };
    const int  r   = mix((g_config.theme.bg >> 16) & 0xFF, (g_config.theme.fg >> 16) & 0xFF);
    const int  g   = mix((g_config.theme.bg >> 8) & 0xFF, (g_config.theme.fg >> 8) & 0xFF);
    const int  b   = mix(g_config.theme.bg & 0xFF, g_config.theme.fg & 0xFF);
    return RGB(r, g, b);
}

// Applies Hyprland-style rounded corners and active/inactive border color via
// DWM (Windows 11+; silently ignored on older Windows builds).
void styleTiledWindow(HWND hwnd, bool focused) {
    constexpr DWORD kCornerAttr   = 33; // DWMWA_WINDOW_CORNER_PREFERENCE
    constexpr DWORD kBorderAttr   = 34; // DWMWA_BORDER_COLOR
    const DWORD     round         = 2;  // DWMWCP_ROUND
    const COLORREF  borderColor   = focused ? toColorRef(g_config.theme.accent) : inactiveBorderColor();
    DwmSetWindowAttribute(hwnd, kCornerAttr, &round, sizeof(round));
    DwmSetWindowAttribute(hwnd, kBorderAttr, &borderColor, sizeof(borderColor));
}

void restoreWindowStyle(HWND hwnd) {
    constexpr DWORD kCornerAttr = 33;
    constexpr DWORD kBorderAttr = 34;
    const DWORD     defCorner   = 0;          // DWMWCP_DEFAULT
    const COLORREF  defBorder   = 0xFFFFFFFF; // DWMWA_COLOR_DEFAULT
    DwmSetWindowAttribute(hwnd, kCornerAttr, &defCorner, sizeof(defCorner));
    DwmSetWindowAttribute(hwnd, kBorderAttr, &defBorder, sizeof(defBorder));
}

std::unique_ptr<hw::layout::ILayout> createLayout(const std::string& name) {
    auto layout = hw::layout::makeLayout(name);

    if (auto* master = dynamic_cast<hw::layout::MasterLayout*>(layout.get())) {
        master->setMasterCount(g_config.masterCount);
        master->setMasterRatio(g_config.masterRatio);
    }

    if (auto* dwindle = dynamic_cast<hw::layout::DwindleLayout*>(layout.get()))
        dwindle->setSplitMultiplier(g_config.splitMultiplier);

    return layout;
}

hw::layout::ILayout& workspaceLayout(HMONITOR monitor, int workspace) {
    auto& state = g_monitorStates[monitor];
    auto& slot  = state.layouts[workspace];
    if (!slot)
        slot = createLayout(g_config.layout);
    return *slot;
}

hw::layout::ILayout& activeLayout() {
    const HMONITOR monitor = targetMonitor();
    return workspaceLayout(monitor, g_monitorStates[monitor].activeWorkspace);
}

// Creates state entries for every attached monitor so per-monitor queries
// (getmonitor) work even before a window lands on a monitor.
void ensureMonitorStates() {
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR monitor, HDC, LPRECT, LPARAM) -> BOOL {
                            g_monitorStates.try_emplace(monitor);
                            return TRUE;
                        },
                        0);
}

void publishOptions() {
    ensureMonitorStates();

    int         workspace = 1;
    std::string layout    = g_config.layout;

    const HMONITOR monitor = targetMonitor();
    if (const auto monitorIt = g_monitorStates.find(monitor); monitorIt != g_monitorStates.end()) {
        workspace = monitorIt->second.activeWorkspace;
        if (const auto layoutIt = monitorIt->second.layouts.find(workspace); layoutIt != monitorIt->second.layouts.end() && layoutIt->second)
            layout = layoutIt->second->name();
    }

    std::vector<MonitorSnapshot> monitors;
    monitors.reserve(g_monitorStates.size());
    for (const auto& [handle, state] : g_monitorStates) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(handle, &info))
            continue;

        MonitorSnapshot snapshot;
        snapshot.rect      = info.rcMonitor;
        snapshot.workspace = state.activeWorkspace;
        snapshot.layout    = g_config.layout;
        if (const auto layoutIt = state.layouts.find(state.activeWorkspace); layoutIt != state.layouts.end() && layoutIt->second)
            snapshot.layout = layoutIt->second->name();
        monitors.push_back(std::move(snapshot));
    }

    std::lock_guard lock(g_optionsMutex);
    g_options = OptionsSnapshot{.gapsIn           = g_config.gapsIn,
                                .gapsOut          = g_config.gapsOut,
                                .tiling           = g_tiling,
                                .workspace        = workspace,
                                .layout           = layout,
                                .masterRatio      = g_config.masterRatio,
                                .masterCount      = g_config.masterCount,
                                .barEnabled       = g_config.barEnabled,
                                .barEdge          = g_config.barEdge,
                                .barSize          = g_config.barSize,
                                .shellHideTaskbar = g_config.shellHideTaskbar,
                                .shellHideDesktop = g_config.shellHideDesktop,
                                .monitors         = std::move(monitors)};

    // Same state for the shared-memory API: frontends wake up on the event
    // instead of polling the pipe.
    HyprwinState state{};
    state.version          = HYPRWIN_API_VERSION;
    state.tiling           = g_tiling ? 1u : 0u;
    state.gapsIn           = g_config.gapsIn;
    state.gapsOut          = g_config.gapsOut;
    state.workspace        = workspace;
    state.masterCount      = g_config.masterCount;
    state.masterRatio      = g_config.masterRatio;
    state.barEnabled       = g_config.barEnabled ? 1u : 0u;
    state.barSize          = g_config.barSize;
    state.shellHideTaskbar = g_config.shellHideTaskbar ? 1u : 0u;
    state.shellHideDesktop = g_config.shellHideDesktop ? 1u : 0u;
    state.themeBg          = g_config.theme.bg;
    state.themeFg          = g_config.theme.fg;
    state.themeAccent      = g_config.theme.accent;
    state.themeBarBg       = g_config.theme.barBg;
    state.themeBarFg       = g_config.theme.barFg;
    state.themeBarActive   = g_config.theme.barActive;
    lstrcpynA(state.layout, layout.c_str(), static_cast<int>(sizeof(state.layout)));
    lstrcpynA(state.barEdge, g_config.barEdge.c_str(), static_cast<int>(sizeof(state.barEdge)));

    // Publish tracked windows and their workspace assignments so hyprbar can
    // show real app icons inside each workspace pill in real time.
    state.windowCount = 0;
    for (const auto& [id, assignment] : g_windowWorkspace) {
        if (state.windowCount >= HYPRWIN_MAX_TRACKED)
            break;
        const HWND hwnd = toHwnd(id);
        if (!IsWindow(hwnd))
            continue;
        if (!IsWindowVisible(hwnd) && !g_hiddenByWorkspace.contains(id) && !IsIconic(hwnd))
            continue;
        state.windowHwnds[state.windowCount]      = static_cast<uint64_t>(id);
        state.windowWorkspaces[state.windowCount] = assignment.second;
        ++state.windowCount;
    }

    hyprwin_host_publish(&state);
}

// Bar windows reserve space on their edge so tiled windows never sit under
// the bar. Collected fresh on every retile: bars come and go independently.
void collectBarRects() {
    g_barRects.clear();

    HWND bar = nullptr;
    while ((bar = FindWindowExW(nullptr, bar, kBarWindowClass, nullptr))) {
        RECT rect{};
        if (IsWindowVisible(bar) && GetWindowRect(bar, &rect))
            g_barRects.push_back(rect);
    }
}

bool sameRects(const std::vector<RECT>& a, const std::vector<RECT>& b) {
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].left != b[i].left || a[i].top != b[i].top || a[i].right != b[i].right || a[i].bottom != b[i].bottom)
            return false;
    }
    return true;
}

void reserveBarSpace(RECT& work) {
    for (const RECT& bar : g_barRects) {
        if (bar.right <= work.left || bar.left >= work.right || bar.bottom <= work.top || bar.top >= work.bottom)
            continue;

        // Shrink the edge the bar sits on; clamped so the area can never
        // invert when a bar overlaps more than one edge.
        if (bar.right - bar.left >= bar.bottom - bar.top) {
            if (std::abs(bar.top - work.top) <= std::abs(work.bottom - bar.bottom))
                work.top = std::max(work.top, std::min(bar.bottom, work.bottom));
            else
                work.bottom = std::min(work.bottom, std::max(bar.top, work.top));
        } else {
            if (std::abs(bar.left - work.left) <= std::abs(work.right - bar.right))
                work.left = std::max(work.left, std::min(bar.right, work.right));
            else
                work.right = std::min(work.right, std::max(bar.left, work.left));
        }
    }
}

hw::layout::Rect visibleRectOf(HWND hwnd) {
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r))))
        GetWindowRect(hwnd, &r);
    return {r.left, r.top, r.right - r.left, r.bottom - r.top};
}

bool sameRect(const hw::layout::Rect& a, const hw::layout::Rect& b, int tol = 2) {
    return std::abs(a.x - b.x) <= tol && std::abs(a.y - b.y) <= tol && std::abs(a.w - b.w) <= tol && std::abs(a.h - b.h) <= tol;
}

void stepWindowAnims() {
    if (g_windowAnims.empty()) {
        if (g_animTimerActive) {
            KillTimer(g_messageWindow, kAnimTimer);
            g_animTimerActive = false;
        }
        return;
    }

    g_inAnimStep        = true;
    const ULONGLONG now = GetTickCount64();
    for (auto it = g_windowAnims.begin(); it != g_windowAnims.end();) {
        const HWND hwnd = toHwnd(it->first);
        if (!IsWindow(hwnd) || IsIconic(hwnd)) {
            it = g_windowAnims.erase(it);
            continue;
        }
        const float raw   = std::clamp(static_cast<float>(now - it->second.startMs) / static_cast<float>(it->second.durMs), 0.f, 1.f);
        const float inv   = 1.f - raw;
        const float eased = 1.f - inv * inv * inv; // easeOutCubic
        hw::layout::Rect cur{
            it->second.from.x + static_cast<int>((it->second.to.x - it->second.from.x) * eased),
            it->second.from.y + static_cast<int>((it->second.to.y - it->second.from.y) * eased),
            it->second.from.w + static_cast<int>((it->second.to.w - it->second.from.w) * eased),
            it->second.from.h + static_cast<int>((it->second.to.h - it->second.from.h) * eased),
        };
        moveVisible(hwnd, cur);
        if (raw >= 1.f)
            it = g_windowAnims.erase(it);
        else
            ++it;
    }
    g_inAnimStep = false;

    if (g_windowAnims.empty() && g_animTimerActive) {
        KillTimer(g_messageWindow, kAnimTimer);
        g_animTimerActive = false;
    }
}

// Smoothly transitions a window to its tiled box without shrinking it below its
// target size (preventing MINMAXINFO jumps/reflows) and without colliding with
// repeated applyLayout() calls targeting the same rect.
void animateWindowTo(std::uintmax_t id, const hw::layout::Rect& target, bool newlyTiled) {
    const HWND hwnd = toHwnd(id);
    BOOL       anim = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);

    if (!anim || g_shiftResizing) {
        g_windowAnims.erase(id);
        if (!sameRect(visibleRectOf(hwnd), target))
            moveVisible(hwnd, target);
        return;
    }

    if (auto it = g_windowAnims.find(id); it != g_windowAnims.end()) {
        if (sameRect(it->second.to, target))
            return; // already gliding cleanly toward this exact slot
        it->second.from    = visibleRectOf(hwnd);
        it->second.to      = target;
        it->second.startMs = GetTickCount64();
        it->second.durMs   = 140;
        return;
    }

    const hw::layout::Rect cur = visibleRectOf(hwnd);
    if (!newlyTiled && sameRect(cur, target))
        return;

    const hw::layout::Rect start = newlyTiled ? hw::layout::Rect{target.x, target.y + 32, target.w, target.h} : cur;
    g_windowAnims[id]            = WindowAnim{start, target, GetTickCount64(), newlyTiled ? 150ULL : 140ULL};
    if (newlyTiled) {
        g_inAnimStep = true;
        moveVisible(hwnd, start);
        g_inAnimStep = false;
    }
    if (!g_animTimerActive) {
        SetTimer(g_messageWindow, kAnimTimer, kAnimMs, nullptr);
        g_animTimerActive = true;
    }
}

void swapWindowsInWorkspace(HMONITOR monitor, std::uintmax_t a, std::uintmax_t b) {
    if (a == b)
        return;
    auto& state = g_monitorStates[monitor];
    auto& slot  = state.layouts[state.activeWorkspace];
    if (!slot || !slot->contains(a) || !slot->contains(b))
        return;

    auto ids = slot->windows();
    auto ia  = std::find(ids.begin(), ids.end(), a);
    auto ib  = std::find(ids.begin(), ids.end(), b);
    if (ia == ids.end() || ib == ids.end())
        return;
    std::iter_swap(ia, ib);

    const std::string layoutName = slot->name();
    auto              fresh      = createLayout(layoutName);
    for (const auto id : ids)
        fresh->insert(id);
    if (const auto f = slot->focused())
        fresh->focus(*f);
    slot = std::move(fresh);
}

void applyLayout();

// Smart Shift + cursor resizing and window redistribution.
void pollShiftInteraction() {
    if (!g_tiling || isRunningFullscreenGame()) {
        g_shiftResizing = false;
        g_shiftDragWin  = 0;
        return;
    }

    const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    if (!shiftDown) {
        if (g_shiftResizing) {
            g_shiftResizing = false;
            publishOptions();
        }
        g_shiftDragWin = 0;
        g_lastShiftPt  = {-1, -1};
        return;
    }

    POINT pt{};
    if (!GetCursorPos(&pt))
        return;
    if (pt.x == g_lastShiftPt.x && pt.y == g_lastShiftPt.y)
        return;
    g_lastShiftPt = pt;

    const HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!g_monitorStates.contains(monitor))
        return;

    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor, &mi))
        return;
    RECT reserved = g_config.shellHideTaskbar ? mi.rcMonitor : mi.rcWork;
    reserveBarSpace(reserved);
    const hw::layout::Rect usable{reserved.left, reserved.top, reserved.right - reserved.left, reserved.bottom - reserved.top};
    if (usable.w <= 0 || usable.h <= 0)
        return;

    auto& layout = workspaceLayout(monitor, g_monitorStates.at(monitor).activeWorkspace);
    const auto arranged = layout.arrange(usable, g_config.gapsIn, g_config.gapsOut);
    if (arranged.size() < 2)
        return;

    const bool lbtn = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool rbtn = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;

    // 1. Shift + Left-drag: swap/redistribute windows as cursor crosses between tiled slots.
    if (lbtn && !g_shiftResizing) {
        std::uintmax_t hovered = 0;
        for (const auto& [id, box] : arranged) {
            if (pt.x >= box.x && pt.x <= box.x + box.w && pt.y >= box.y && pt.y <= box.y + box.h) {
                hovered = id;
                break;
            }
        }
        if (hovered) {
            if (!g_shiftDragWin) {
                g_shiftDragWin = hovered;
            } else if (g_shiftDragWin != hovered) {
                swapWindowsInWorkspace(monitor, g_shiftDragWin, hovered);
                applyLayout();
                publishOptions();
            }
        }
        return;
    } else {
        g_shiftDragWin = 0;
    }

    // 2. Shift + cursor crossing any internal vertical split seam (or Shift + Right-drag): live resize ratio!
    bool nearSeam = rbtn;
    if (!nearSeam && !g_shiftResizing) {
        for (const auto& [id, box] : arranged) {
            (void)id;
            const int rightEdge = box.x + box.w + g_config.gapsIn / 2;
            if (rightEdge > usable.x + 60 && rightEdge < usable.x + usable.w - 60 && std::abs(pt.x - rightEdge) <= 28) {
                nearSeam = true;
                break;
            }
        }
    }
    if (nearSeam)
        g_shiftResizing = true;

    if (g_shiftResizing) {
        const float ratio = std::clamp(static_cast<float>(pt.x - usable.x) / static_cast<float>(usable.w), 0.20f, 0.80f);
        if (std::fabs(ratio - g_config.masterRatio) >= 0.006f) {
            g_config.masterRatio = ratio;
            if (auto* m = dynamic_cast<hw::layout::MasterLayout*>(&layout))
                m->setMasterRatio(g_config.masterRatio);
            if (auto* d = dynamic_cast<hw::layout::DwindleLayout*>(&layout))
                d->setSplitRatio(g_config.masterRatio);
            applyLayout();
        }
    }
}

void applyLayout() {
    if (!g_tiling || isRunningFullscreenGame())
        return;

    const HWND     fg                = GetForegroundWindow();
    const HMONITOR fullscreenMonitor = isFullscreenWindow(fg) ? MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) : nullptr;

    collectBarRects();

    std::vector<HMONITOR> monitors;
    monitors.reserve(g_monitorStates.size());
    for (const auto& [monitor, state] : g_monitorStates)
        monitors.push_back(monitor);

    for (const HMONITOR monitor : monitors) {
        if (fullscreenMonitor && monitor == fullscreenMonitor)
            continue;
        MONITORINFO monitorInfo{};
        monitorInfo.cbSize = sizeof(monitorInfo);
        if (!GetMonitorInfoW(monitor, &monitorInfo))
            continue;

        // Hiding the taskbar does not grow the work area Explorer reported,
        // so when it is hidden lay out over the full monitor and let the bar
        // reserve only its own edge.
        RECT reserved = g_config.shellHideTaskbar ? monitorInfo.rcMonitor : monitorInfo.rcWork;
        reserveBarSpace(reserved);
        const hw::layout::Rect usable{
            reserved.left,
            reserved.top,
            reserved.right - reserved.left,
            reserved.bottom - reserved.top,
        };

        auto& layout = workspaceLayout(monitor, g_monitorStates.at(monitor).activeWorkspace);

        for (const auto& [id, box] : layout.arrange(usable, g_config.gapsIn, g_config.gapsOut)) {
            const HWND hwnd = toHwnd(id);
            if (!IsWindow(hwnd) || IsIconic(hwnd))
                continue;

            if (IsZoomed(hwnd))
                ShowWindow(hwnd, SW_RESTORE);

            const bool newlyTiled = !g_originalPlacement.contains(id);
            if (newlyTiled) {
                RECT placement{};
                if (GetWindowRect(hwnd, &placement))
                    g_originalPlacement.emplace(id, placement);
            }

            animateWindowTo(id, box, newlyTiled);
            styleTiledWindow(hwnd, id == g_focused);
        }

        // Monocle stacks every window on the same box: keep the focused one on top.
        if (const auto focused = layout.focused()) {
            const HWND hwnd = toHwnd(*focused);
            if (IsWindow(hwnd))
                SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

// Reconciles window assignments and per-workspace layouts, then hides or
// shows windows depending on which workspace is active on their monitor.
void syncWorkspaces(bool switchingWorkspace = false) {
    const auto windows    = enumerateCandidates();
    const HWND foreground = GetForegroundWindow();

    for (const HWND hwnd : windows) {
        const auto id        = toId(hwnd);
        const bool isHidden  = g_hiddenByWorkspace.contains(id);
        const bool isVisible = IsWindowVisible(hwnd) != FALSE;
        const bool isMin     = IsIconic(hwnd) != FALSE;

        // Do not pre-assign invisible background/tray windows to workspace 1;
        // wait until the user actually shows/opens them so they join whichever
        // workspace is active at that moment.
        if (!isVisible && !isHidden && !isMin)
            continue;

        const auto monitor   = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        const int  activeWs  = g_monitorStates[monitor].activeWorkspace;

        auto [position, inserted] = g_windowWorkspace.try_emplace(id, std::make_pair(monitor, activeWs));

        if (!inserted) {
            // A window dragged to another monitor joins that monitor's active workspace.
            if (position->second.first != monitor) {
                position->second = std::make_pair(monitor, activeWs);
                g_hiddenByWorkspace.erase(id);
            }
            // Only outside a workspace switch: if the user explicitly re-opened or
            // restored an app from another workspace (e.g. from the Dock, Search, or
            // single-instance relaunch), adopt it into the current active workspace.
            else if (!switchingWorkspace && isVisible && !isMin && position->second.second != activeWs &&
                     (hwnd == foreground || isHidden)) {
                position->second = std::make_pair(monitor, activeWs);
                g_hiddenByWorkspace.erase(id);
            }
        }
    }

    std::unordered_set<std::uintmax_t> alive;
    alive.reserve(windows.size());
    for (const HWND hwnd : windows)
        alive.insert(toId(hwnd));

    for (auto it = g_windowWorkspace.begin(); it != g_windowWorkspace.end();) {
        if (!alive.contains(it->first))
            it = g_windowWorkspace.erase(it);
        else
            ++it;
    }

    // Group managed windows per monitor/workspace in z-order. Minimized
    // windows keep their assignment but do not occupy a tile.
    std::unordered_map<HMONITOR, std::unordered_map<int, std::vector<std::uintmax_t>>> grouped;
    for (const HWND hwnd : windows) {
        const auto id = toId(hwnd);
        if (IsIconic(hwnd))
            continue;
        if (!IsWindowVisible(hwnd) && !g_hiddenByWorkspace.contains(id))
            continue;

        const auto& [monitor, workspace] = g_windowWorkspace.at(id);
        grouped[monitor][workspace].push_back(id);
    }

    const auto assignedIn = [&grouped](HMONITOR monitor, int workspace, std::uintmax_t id) {
        const auto monitorIt = grouped.find(monitor);
        if (monitorIt == grouped.end())
            return false;
        const auto workspaceIt = monitorIt->second.find(workspace);
        if (workspaceIt == monitorIt->second.end())
            return false;
        const auto& ids = workspaceIt->second;
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    };

    for (auto& [monitor, state] : g_monitorStates) {
        for (auto& [workspace, layout] : state.layouts) {
            if (!layout)
                continue;
            for (const auto id : layout->windows()) {
                if (!assignedIn(monitor, workspace, id))
                    layout->remove(id);
            }
        }
    }

    for (auto& [monitor, byWorkspace] : grouped) {
        for (auto& [workspace, ids] : byWorkspace) {
            auto& layout = workspaceLayout(monitor, workspace);
            for (const auto id : ids) {
                if (!layout.contains(id))
                    layout.insert(id);
            }
        }
    }

    // Hide inactive workspaces, restore the ones we hid. Tag each managed
    // window with a Win32 property so a restart/crash recovers every workspace.
    for (const auto& [id, assignment] : g_windowWorkspace) {
        const HWND hwnd = toHwnd(id);
        if (!IsWindow(hwnd))
            continue;

        SetPropW(hwnd, kWsPropName, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(assignment.second)));

        const auto monitorIt = g_monitorStates.find(assignment.first);
        const bool active    = monitorIt != g_monitorStates.end() && monitorIt->second.activeWorkspace == assignment.second;

        if (active) {
            if (g_hiddenByWorkspace.erase(id) > 0)
                ShowWindow(hwnd, SW_SHOWNORMAL);
        } else if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
            ShowWindow(hwnd, SW_HIDE);
            g_hiddenByWorkspace.insert(id);
        }
    }
}

// Recovers windows that were hidden on inactive workspaces before a restart or
// unexpected crash, restoring them to their exact workspace (or showing them
// immediately if they belong to workspace 1).
void recoverOrphanedWindows() {
    EnumWindows(
        [](HWND hwnd, LPARAM) -> BOOL {
            if (!IsWindow(hwnd))
                return TRUE;
            const HANDLE prop = GetPropW(hwnd, kWsPropName);
            if (!prop)
                return TRUE;

            const int  ws  = std::clamp(static_cast<int>(reinterpret_cast<INT_PTR>(prop)), 1, 9);
            const auto id  = toId(hwnd);
            const auto mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);

            g_windowWorkspace[id] = std::make_pair(mon, ws);
            if (!IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
                if (ws == g_monitorStates[mon].activeWorkspace) {
                    ShowWindow(hwnd, SW_SHOWNORMAL);
                } else {
                    g_hiddenByWorkspace.insert(id);
                }
            }
            return TRUE;
        },
        0);
}

void focusNext(bool forward) {
    const auto ids = activeLayout().windows();
    if (ids.size() < 2)
        return;

    const auto  it    = std::find(ids.begin(), ids.end(), g_focused);
    std::size_t index = it == ids.end() ? 0 : static_cast<std::size_t>(it - ids.begin());

    if (forward)
        index = (index + 1) % ids.size();
    else
        index = (index + ids.size() - 1) % ids.size();

    const HWND hwnd = toHwnd(ids[index]);
    if (IsWindow(hwnd))
        SetForegroundWindow(hwnd);
}

void switchWorkspaceOn(HMONITOR monitor, int workspace) {
    if (!g_tiling)
        return;

    if (g_monitorStates[monitor].activeWorkspace == workspace)
        return;

    g_monitorStates[monitor].activeWorkspace = workspace;

    syncWorkspaces(true);
    applyLayout();

    if (const auto focused = workspaceLayout(monitor, workspace).focused()) {
        const HWND hwnd = toHwnd(*focused);
        if (IsWindow(hwnd))
            SetForegroundWindow(hwnd);
    }

    publishOptions();
}

void switchWorkspace(int workspace) {
    switchWorkspaceOn(targetMonitor(), workspace);
}

// Used by the bar: switches the workspace of the monitor under a screen
// point, so clicking a bar affects the monitor it belongs to.
void switchWorkspaceAt(const POINT& point, int workspace) {
    switchWorkspaceOn(MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST), workspace);
}

void moveFocusedToWorkspace(int workspace) {
    if (!g_tiling || !g_focused)
        return;

    const HWND hwnd = toHwnd(g_focused);
    if (!IsWindow(hwnd))
        return;

    const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    g_windowWorkspace[g_focused] = std::make_pair(monitor, workspace);

    syncWorkspaces();
    applyLayout();
    publishOptions();
}

// Coalesces bursts of window events into a single retile.
void scheduleRetile() {
    if (g_retilePending)
        return;

    g_retilePending = true;
    if (!SetTimer(g_messageWindow, kRetileTimer, kRetileDelayMs, nullptr))
        g_retilePending = false;
}

void setTiling(bool enabled) {
    if (g_tiling == enabled)
        return;

    g_tiling = enabled;

    if (enabled) {
        syncWorkspaces();
        applyLayout();
        publishOptions();
        return;
    }

    for (const auto id : g_hiddenByWorkspace) {
        const HWND hwnd = toHwnd(id);
        if (IsWindow(hwnd)) {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            RemovePropW(hwnd, kWsPropName);
        }
    }
    g_hiddenByWorkspace.clear();

    for (const auto& [id, placement] : g_originalPlacement) {
        const HWND hwnd = toHwnd(id);
        if (!IsWindow(hwnd))
            continue;
        RemovePropW(hwnd, kWsPropName);
        SetWindowPos(hwnd, nullptr, placement.left, placement.top, placement.right - placement.left, placement.bottom - placement.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        restoreWindowStyle(hwnd);
    }

    g_originalPlacement.clear();

    for (auto& [monitor, state] : g_monitorStates)
        state.layouts.clear();

    g_focused = 0;
    publishOptions();
}

void chooseLayout(const std::string& name) {
    const HMONITOR monitor = targetMonitor();
    auto&          state   = g_monitorStates[monitor];
    auto&          slot    = state.layouts[state.activeWorkspace];

    auto previous = std::move(slot);
    auto fresh    = createLayout(name);
    if (previous) {
        for (const auto id : previous->windows())
            fresh->insert(id);
        if (const auto focused = previous->focused())
            fresh->focus(*focused);
    }
    slot = std::move(fresh);

    if (g_tiling) {
        syncWorkspaces();
        applyLayout();
    }

    publishOptions();
}

void cycleLayout() {
    static constexpr const char* kLayouts[] = {"dwindle", "master", "monocle"};
    constexpr std::size_t        kCount     = sizeof(kLayouts) / sizeof(kLayouts[0]);

    const std::string current = activeLayout().name();
    std::size_t       index   = 0;
    for (std::size_t i = 0; i < kCount; ++i) {
        if (current == kLayouts[i])
            index = i;
    }

    chooseLayout(kLayouts[(index + 1) % kCount]);
}

void handleOption(Option option, LPARAM value) {
    switch (option) {
        case Option::GapsIn: g_config.gapsIn = std::max(0, static_cast<int>(value)); break;
        case Option::GapsOut: g_config.gapsOut = std::max(0, static_cast<int>(value)); break;
        case Option::Tiling: setTiling(value != 0); break;
        case Option::Layout: chooseLayout(value == 0 ? "dwindle" : value == 1 ? "master" : "monocle"); break;
        case Option::Workspace: switchWorkspace(std::clamp(static_cast<int>(value), 1, 9)); break;
        case Option::MasterRatio:
            g_config.masterRatio = std::clamp(static_cast<float>(value) / 1000.f, 0.1f, 0.9f);
            if (auto* master = dynamic_cast<hw::layout::MasterLayout*>(&activeLayout()))
                master->setMasterRatio(g_config.masterRatio);
            break;
        case Option::MasterCount:
            g_config.masterCount = std::max(1, static_cast<int>(value));
            if (auto* master = dynamic_cast<hw::layout::MasterLayout*>(&activeLayout()))
                master->setMasterCount(g_config.masterCount);
            break;
    }

    if (g_tiling && (option == Option::GapsIn || option == Option::GapsOut || option == Option::MasterRatio || option == Option::MasterCount))
        applyLayout();

    publishOptions();
}

// Re-asserts the shell surface. Idempotent and cheap, so the once-a-second
// watchdog can call it every tick and put the taskbar back down if Explorer
// decided to show it again.
void applyShellSurface() {
    hw::platform::setShellSurfaceHidden(g_config.shellHideTaskbar, g_config.shellHideDesktop);
}

// Reloads hyprwin.conf at runtime, mirroring Hyprland's live config reload.
void reloadConfig() {
    const bool        previousTiling = g_tiling;
    const std::string previousLayout = activeLayout().name();

    g_config = hw::loadConfig(L"hyprwin.conf");
    applyShellSurface();

    if (g_config.tiling != previousTiling)
        setTiling(g_config.tiling);

    if (g_config.layout != previousLayout)
        chooseLayout(g_config.layout);

    if (auto* master = dynamic_cast<hw::layout::MasterLayout*>(&activeLayout())) {
        master->setMasterCount(g_config.masterCount);
        master->setMasterRatio(g_config.masterRatio);
    }

    if (auto* dwindle = dynamic_cast<hw::layout::DwindleLayout*>(&activeLayout()))
        dwindle->setSplitMultiplier(g_config.splitMultiplier);

    if (g_tiling)
        applyLayout();

    publishOptions();
}

void checkConfigReload() {
    std::error_code             error;
    const std::filesystem::path path(L"hyprwin.conf");
    if (!std::filesystem::exists(path, error))
        return;

    const auto writeTime = std::filesystem::last_write_time(path, error);
    if (error || writeTime == g_configWriteTime)
        return;

    g_configWriteTime = writeTime;
    reloadConfig();
}

// Bars can appear or vanish independently of window events (their process is
// started or stopped by the user), so re-check their reserved space once a
// second and retile when it changed.
void syncBarSpace() {
    const auto previous = g_barRects;
    collectBarRects();
    if (g_tiling && !sameRects(previous, g_barRects))
        applyLayout();
}

void executeCommand(Command command, LPARAM argument = 0) {
    switch (command) {
        case Command::Quit: DestroyWindow(g_messageWindow); break;
        case Command::ToggleTiling: setTiling(!g_tiling); break;
        case Command::FocusNext: focusNext(true); break;
        case Command::FocusPrev: focusNext(false); break;
        case Command::LayoutDwindle: chooseLayout("dwindle"); break;
        case Command::LayoutMaster: chooseLayout("master"); break;
        case Command::LayoutMonocle: chooseLayout("monocle"); break;
        case Command::LayoutCycle: cycleLayout(); break;
        case Command::WorkspaceSwitch: switchWorkspace(static_cast<int>(argument)); break;
        case Command::WorkspaceMove: moveFocusedToWorkspace(static_cast<int>(argument)); break;
        case Command::WorkspaceSwitchAt: break; // unpacked in the message handler
    }
}

void addTrayIcon() {
    g_trayIcon              = {};
    g_trayIcon.cbSize       = sizeof(g_trayIcon);
    g_trayIcon.hWnd         = g_messageWindow;
    g_trayIcon.uID          = 1;
    g_trayIcon.uFlags       = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_trayIcon.uCallbackMessage = kMsgTray;
    g_trayIcon.hIcon        = LoadIconW(nullptr, IDI_APPLICATION);
    lstrcpynW(g_trayIcon.szTip, L"Hyprwin", static_cast<int>(std::size(g_trayIcon.szTip)));
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_trayIcon) != FALSE;
}

void removeTrayIcon() {
    if (!g_trayAdded)
        return;
    Shell_NotifyIconW(NIM_DELETE, &g_trayIcon);
    g_trayAdded = false;
}

// Opens the shell. hyprwin-settings is the *fallback* surface: it only runs
// when hyprshell.exe is missing from the install directory or refuses to
// start, so there is exactly one primary way to manage the system.
std::filesystem::path executableDir() {
    std::wstring modulePath(MAX_PATH, L'\0');
    const DWORD  moduleLength = GetModuleFileNameW(nullptr, modulePath.data(), static_cast<DWORD>(modulePath.size()));
    return moduleLength > 0 && moduleLength < modulePath.size() ? std::filesystem::path(modulePath.substr(0, moduleLength)).parent_path()
                                                               : std::filesystem::path(L".");
}

std::filesystem::path workingDir() {
    std::wstring currentDir(MAX_PATH, L'\0');
    const DWORD  currentLength = GetCurrentDirectoryW(static_cast<DWORD>(currentDir.size()), currentDir.data());
    return currentLength > 0 && currentLength < currentDir.size() ? std::filesystem::path(currentDir.substr(0, currentLength)) : executableDir();
}

// Executables live next to us, the config lives in the working directory the
// core was started from, so every frontend reads the same hyprwin.conf.
bool launchBeside(const std::filesystem::path& executable) {
    if (!std::filesystem::exists(executable))
        return false;

    const std::filesystem::path workDir = workingDir();

    SHELLEXECUTEINFOW info{};
    info.cbSize      = sizeof(info);
    info.fMask       = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    info.lpVerb      = L"open";
    info.lpFile      = executable.c_str();
    info.lpDirectory = workDir.c_str();
    info.nShow       = SW_SHOWNORMAL;
    return ShellExecuteExW(&info) != FALSE;
}

void launchShell() {
    const std::filesystem::path exeDir = executableDir();

    if (launchBeside(exeDir / L"hyprshell.exe"))
        return;

    if (!launchBeside(exeDir / L"hyprwin-settings.exe"))
        MessageBoxW(g_messageWindow, L"Neither hyprshell.exe nor hyprwin-settings.exe could be started.", L"Hyprwin",
                    MB_ICONWARNING | MB_OK);
}

// The bar is part of the shell face: when it is enabled, bring it up with the
// core instead of waiting for the user to start a second executable.
void ensureBar();

// FindWindowW does not reliably see tool windows, so lookups enumerate: a
// missed lookup would leave the shell running after the core is gone.
struct ClassSearch {
    const wchar_t* className;
    HWND           found;
};

BOOL CALLBACK enumClassProc(HWND hwnd, LPARAM data) {
    auto& search = *reinterpret_cast<ClassSearch*>(data);

    wchar_t className[64]{};
    if (GetClassNameW(hwnd, className, std::size(className)) != 0 && lstrcmpW(className, search.className) == 0)
        search.found = hwnd;

    return search.found == nullptr;
}

HWND findWindowByClass(const wchar_t* className) {
    ClassSearch search{className, nullptr};
    EnumWindows(enumClassProc, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

// The shell is a frontend of this process, so it must not outlive us: quitting
// Hyprwin restores the desktop, and a shell left behind would keep showing a
// core that is no longer there. WM_QUIT lets it leave its message loop on its
// own instead of being torn down mid-paint.
void stopShell() {
    const HWND shell = findWindowByClass(L"HyprwinShellWindow");
    if (!shell)
        return;

    DWORD processId = 0;
    if (const DWORD threadId = GetWindowThreadProcessId(shell, &processId); threadId != 0 && processId != GetCurrentProcessId())
        PostThreadMessageW(threadId, WM_QUIT, 0, 0);
}

void ensureBar() {
    if (!g_config.barEnabled || findWindowByClass(L"HyprwinBarWindow"))
        return;

    g_launchedBar = launchBeside(executableDir() / L"hyprbar.exe");
}

// Only a bar this process started is ours to stop: one the user launched by
// hand keeps running after the core exits.
void stopBar() {
    if (!g_launchedBar)
        return;

    g_launchedBar = false;

    const HWND bar = findWindowByClass(L"HyprwinBarWindow");
    if (!bar)
        return;

    DWORD processId = 0;
    if (const DWORD threadId = GetWindowThreadProcessId(bar, &processId); threadId != 0 && processId != GetCurrentProcessId())
        PostThreadMessageW(threadId, WM_QUIT, 0, 0);
}

void showTrayMenu() {
    POINT cursor{};
    GetCursorPos(&cursor);

    const HMENU menu = CreatePopupMenu();
    if (!menu)
        return;

    const std::string currentLayout = activeLayout().name();

    AppendMenuW(menu, MF_STRING, 3, L"Shell");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_tiling ? MF_CHECKED : 0), 1, L"Tiling");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const HMENU layoutMenu = CreatePopupMenu();
    AppendMenuW(layoutMenu, MF_STRING | (currentLayout == "dwindle" ? MF_CHECKED : 0), 10, L"Dwindle");
    AppendMenuW(layoutMenu, MF_STRING | (currentLayout == "master" ? MF_CHECKED : 0), 11, L"Master");
    AppendMenuW(layoutMenu, MF_STRING | (currentLayout == "monocle" ? MF_CHECKED : 0), 12, L"Monocle");
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(layoutMenu), L"Layout");

    const HMENU workspaceMenu = CreatePopupMenu();
    const int   activeWorkspace = g_monitorStates[targetMonitor()].activeWorkspace;
    for (int i = 1; i <= 9; ++i) {
        const std::wstring label = L"Workspace " + std::to_wstring(i);
        AppendMenuW(workspaceMenu, MF_STRING | (i == activeWorkspace ? MF_CHECKED : 0), 100 + i, label.c_str());
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(workspaceMenu), L"Workspace");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 2, L"Quit");

    SetForegroundWindow(g_messageWindow);
    const UINT choice = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, cursor.x, cursor.y, 0, g_messageWindow, nullptr);
    PostMessageW(g_messageWindow, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (choice == 0)
        return;

    if (choice == 1) {
        executeCommand(Command::ToggleTiling);
        return;
    }
    if (choice == 2) {
        executeCommand(Command::Quit);
        return;
    }
    if (choice == 3) {
        launchShell();
        return;
    }
    if (choice >= 10 && choice <= 12) {
        executeCommand(choice == 10 ? Command::LayoutDwindle : choice == 11 ? Command::LayoutMaster : Command::LayoutMonocle);
        return;
    }
    if (choice >= 101 && choice <= 109)
        switchWorkspace(choice - 100);
}

void handleRetile() {
    if (!g_tiling)
        return;

    const HWND foreground = GetForegroundWindow();
    if (foreground && isTileable(foreground))
        g_focused = toId(foreground);

    syncWorkspaces();

    if (g_focused) {
        auto& layout = activeLayout();
        if (layout.contains(g_focused))
            layout.focus(g_focused);
    }

    applyLayout();
    publishOptions();
}

void handleDisplayChange() {
    // Cancel in-flight animations whose rects belong to the previous monitor topology.
    g_windowAnims.clear();
    if (g_animTimerActive && g_messageWindow) {
        KillTimer(g_messageWindow, kAnimTimer);
        g_animTimerActive = false;
    }
    g_shiftResizing = false;
    g_shiftDragWin  = 0;

    std::unordered_set<HMONITOR> liveMonitors;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR mon, HDC, LPRECT, LPARAM lp) -> BOOL {
            reinterpret_cast<std::unordered_set<HMONITOR>*>(lp)->insert(mon);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&liveMonitors));

    const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    if (primary)
        liveMonitors.insert(primary);

    // Rescue any windows assigned to a disconnected monitor onto the primary monitor.
    const int primaryWs = primary ? g_monitorStates[primary].activeWorkspace : 1;
    for (auto& [id, assignment] : g_windowWorkspace) {
        if (!liveMonitors.contains(assignment.first) && primary) {
            assignment = std::make_pair(primary, primaryWs);
            if (g_hiddenByWorkspace.erase(id) > 0) {
                const HWND h = toHwnd(id);
                if (IsWindow(h))
                    ShowWindow(h, SW_SHOWNORMAL);
            }
        }
    }

    // Prune disconnected HMONITORs from g_monitorStates so nothing touches stale handles.
    for (auto it = g_monitorStates.begin(); it != g_monitorStates.end();) {
        if (!liveMonitors.contains(it->first))
            it = g_monitorStates.erase(it);
        else
            ++it;
    }

    if (g_tiling) {
        syncWorkspaces(true);
        applyLayout();
    }
    publishOptions();
}

LONG WINAPI crashSafetyFilter(EXCEPTION_POINTERS*) {
    // Safety net: never leave the user with hidden taskbar or stranded windows.
    hw::platform::restoreShellSurface();
    for (const auto id : g_hiddenByWorkspace) {
        const HWND hwnd = toHwnd(id);
        if (IsWindow(hwnd))
            ShowWindow(hwnd, SW_SHOWNORMAL);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void CALLBACK onWinEvent(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG, DWORD, DWORD) {
    if (g_inAnimStep || !hwnd || hwnd == g_messageWindow)
        return;
    if (event >= EVENT_OBJECT_CREATE && idObject != OBJID_WINDOW)
        return;

    scheduleRetile();
}

LRESULT CALLBACK messageWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (g_taskbarCreatedMessage && message == g_taskbarCreatedMessage) {
        // Explorer restarted: the notification icon is gone, add it back.
        addTrayIcon();
        return 0;
    }

    switch (message) {
        case WM_HOTKEY:
            if (wParam >= HK_WORKSPACE_BASE + 1 && wParam <= HK_WORKSPACE_BASE + 9) {
                switchWorkspace(static_cast<int>(wParam - HK_WORKSPACE_BASE));
                return 0;
            }
            if (wParam >= HK_MOVE_WORKSPACE_BASE + 1 && wParam <= HK_MOVE_WORKSPACE_BASE + 9) {
                moveFocusedToWorkspace(static_cast<int>(wParam - HK_MOVE_WORKSPACE_BASE));
                return 0;
            }
            switch (wParam) {
                case HK_QUIT: executeCommand(Command::Quit); break;
                case HK_TOGGLE_TILING: executeCommand(Command::ToggleTiling); break;
                case HK_FOCUS_NEXT: executeCommand(Command::FocusNext); break;
                case HK_FOCUS_PREV: executeCommand(Command::FocusPrev); break;
                case HK_CYCLE_LAYOUT: executeCommand(Command::LayoutCycle); break;
                case HK_SHELL: launchShell(); break;
                case HK_RESIZE_SHRINK:
                case HK_RESIZE_GROW: {
                    const float step = (wParam == HK_RESIZE_GROW) ? 0.05f : -0.05f;
                    g_config.masterRatio = std::clamp(g_config.masterRatio + step, 0.20f, 0.80f);
                    if (auto* m = dynamic_cast<hw::layout::MasterLayout*>(&activeLayout()))
                        m->setMasterRatio(g_config.masterRatio);
                    if (auto* d = dynamic_cast<hw::layout::DwindleLayout*>(&activeLayout()))
                        d->setSplitRatio(g_config.masterRatio);
                    applyLayout();
                    publishOptions();
                    break;
                }
                case HK_MASTER_INC:
                case HK_MASTER_DEC: {
                    const int delta = (wParam == HK_MASTER_INC) ? 1 : -1;
                    g_config.masterCount = std::clamp(g_config.masterCount + delta, 1, 4);
                    if (auto* m = dynamic_cast<hw::layout::MasterLayout*>(&activeLayout()))
                        m->setMasterCount(g_config.masterCount);
                    applyLayout();
                    publishOptions();
                    break;
                }
                default: break;
            }
            return 0;
        case kMsgDispatch: {
            const auto command = static_cast<Command>(wParam & 0xFFFF);
            if (command == Command::WorkspaceSwitchAt) {
                const POINT point{static_cast<SHORT>(LOWORD(lParam)), static_cast<SHORT>(HIWORD(lParam))};
                switchWorkspaceAt(point, static_cast<int>(wParam >> 16));
                return 0;
            }
            executeCommand(command, lParam);
            return 0;
        }
        case kMsgOption: handleOption(static_cast<Option>(wParam), lParam); return 0;
        case kMsgTray:
            if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU)
                showTrayMenu();
            else if (LOWORD(lParam) == WM_LBUTTONDBLCLK)
                executeCommand(Command::ToggleTiling);
            return 0;
        case WM_TIMER:
            if (wParam == kRetileTimer) {
                KillTimer(hwnd, kRetileTimer);
                g_retilePending = false;
                handleRetile();
                return 0;
            }
            if (wParam == kConfigTimer) {
                checkConfigReload();
                syncBarSpace();
                applyShellSurface();
                return 0;
            }
            if (wParam == kAnimTimer) {
                stepWindowAnims();
                return 0;
            }
            if (wParam == kShiftTimer) {
                pollShiftInteraction();
                return 0;
            }
            break;
        case WM_DISPLAYCHANGE:
            handleDisplayChange();
            return 0;
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND)
                handleDisplayChange();
            return TRUE;
        case WM_DESTROY:
            stopShell();
            stopBar();
            hw::platform::restoreShellSurface();
            PostQuitMessage(0);
            return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetUnhandledExceptionFilter(crashSafetyFilter);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    SetLastError(0);
    const HANDLE instanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\hyprwin-singleton");
    if (!instanceMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Hyprwin is already running.", L"Hyprwin", MB_ICONINFORMATION | MB_OK);
        return 1;
    }

    // Publish the live state for the frontends through the shared API.
    hyprwin_host_start();

    g_config = hw::loadConfig(L"hyprwin.conf");
    g_tiling = g_config.tiling;
    recoverOrphanedWindows();
    applyShellSurface();
    publishOptions();

    std::error_code configError;
    g_configWriteTime = std::filesystem::last_write_time(L"hyprwin.conf", configError);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize        = sizeof(windowClass);
    windowClass.lpfnWndProc   = messageWindowProc;
    windowClass.hInstance     = instance;
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass))
        return 1;

    g_messageWindow = CreateWindowExW(0, kWindowClass, L"Hyprwin", 0, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);
    if (!g_messageWindow)
        return 1;

    g_taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");
    addTrayIcon();

    // The shell is the face of the system: bring up the bar and the centered
    // shell surface as a welcome, so hiding the taskbar never leaves an empty
    // desktop with no way in.
    ensureBar();
    if (!hasActiveWindow())
        launchShell();

    bool hotkeysOk = RegisterHotKey(g_messageWindow, HK_QUIT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'Q') != FALSE;
    hotkeysOk      = (RegisterHotKey(g_messageWindow, HK_TOGGLE_TILING, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'T') != FALSE) && hotkeysOk;
    hotkeysOk      = (RegisterHotKey(g_messageWindow, HK_FOCUS_NEXT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_RIGHT) != FALSE) && hotkeysOk;
    hotkeysOk      = (RegisterHotKey(g_messageWindow, HK_FOCUS_PREV, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_LEFT) != FALSE) && hotkeysOk;
    hotkeysOk      = (RegisterHotKey(g_messageWindow, HK_CYCLE_LAYOUT, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'L') != FALSE) && hotkeysOk;
    // The shell is the primary surface: with the taskbar hidden it is the
    // only way back in, so it gets its own global hotkey.
    hotkeysOk      = (RegisterHotKey(g_messageWindow, HK_SHELL, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'S') != FALSE) && hotkeysOk;
    RegisterHotKey(g_messageWindow, HK_RESIZE_SHRINK, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_LEFT);
    RegisterHotKey(g_messageWindow, HK_RESIZE_GROW,   MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_RIGHT);
    RegisterHotKey(g_messageWindow, HK_MASTER_INC,    MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_UP);
    RegisterHotKey(g_messageWindow, HK_MASTER_DEC,    MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, VK_DOWN);

    for (int i = 1; i <= 9; ++i) {
        hotkeysOk = (RegisterHotKey(g_messageWindow, HK_WORKSPACE_BASE + i, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, '0' + i) != FALSE) && hotkeysOk;
        hotkeysOk =
            (RegisterHotKey(g_messageWindow, HK_MOVE_WORKSPACE_BASE + i, MOD_CONTROL | MOD_ALT | MOD_SHIFT | MOD_NOREPEAT, '0' + i) != FALSE) && hotkeysOk;
    }

    if (!hotkeysOk)
        MessageBoxW(g_messageWindow, L"Some global hotkeys could not be registered; another application may be using them.", L"Hyprwin",
                    MB_ICONWARNING | MB_OK);

    SetTimer(g_messageWindow, kConfigTimer, kConfigPollMs, nullptr);
    SetTimer(g_messageWindow, kShiftTimer, kShiftPollMs, nullptr);

    const HWINEVENTHOOK objectHook =
        SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_HIDE, nullptr, onWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    const HWINEVENTHOOK foregroundHook =
        SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, onWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    const HWINEVENTHOOK minimizeHook =
        SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, onWinEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    hw::IpcServer ipc;
    ipc.start([](const std::string& request) -> std::string {
        if (request == "ping")
            return "pong";
        if (request == "version")
            return "hyprwin 0.3.0 (stage 2)";

        if (request == "getoption" || request.rfind("getoption ", 0) == 0) {
            const std::string key = request.size() > 10 ? request.substr(10) : std::string();

            std::lock_guard<std::mutex> lock(g_optionsMutex);
            const auto&                options = g_options;

            std::string out;
            const auto  add = [&out](const std::string& line) {
                if (!out.empty())
                    out += '\n';
                out += line;
            };

            if (key.empty() || key == "general:gaps_in")
                add("general:gaps_in = " + std::to_string(options.gapsIn));
            if (key.empty() || key == "general:gaps_out")
                add("general:gaps_out = " + std::to_string(options.gapsOut));
            if (key.empty() || key == "general:tiling")
                add(std::string("general:tiling = ") + (options.tiling ? "true" : "false"));
            if (key.empty() || key == "general:workspace")
                add("general:workspace = " + std::to_string(options.workspace));
            if (key.empty() || key == "general:layout")
                add("general:layout = " + options.layout);
            if (key.empty() || key == "master:mfact")
                add("master:mfact = " + std::to_string(options.masterRatio));
            if (key.empty() || key == "master:mcount")
                add("master:mcount = " + std::to_string(options.masterCount));
            if (key.empty() || key == "bar:enabled")
                add(std::string("bar:enabled = ") + (options.barEnabled ? "true" : "false"));
            if (key.empty() || key == "bar:edge")
                add("bar:edge = " + options.barEdge);
            if (key.empty() || key == "bar:size")
                add("bar:size = " + std::to_string(options.barSize));
            if (key.empty() || key == "shell:hide_taskbar")
                add(std::string("shell:hide_taskbar = ") + (options.shellHideTaskbar ? "true" : "false"));
            if (key.empty() || key == "shell:hide_desktop")
                add(std::string("shell:hide_desktop = ") + (options.shellHideDesktop ? "true" : "false"));

            return out.empty() ? "unknown option: " + key : out;
        }

        // Per-monitor view for the bar: the workspace and layout of the
        // monitor under a screen point. Empty when the point belongs to no
        // known monitor, so callers can fall back to getoption.
        if (request.rfind("getmonitor ", 0) == 0) {
            const std::string rest  = request.substr(11);
            const auto        space = rest.find(' ');
            if (space == std::string::npos)
                return "usage: getmonitor <x> <y>";

            const POINT point{std::atoi(rest.substr(0, space).c_str()), std::atoi(rest.substr(space + 1).c_str())};

            std::lock_guard<std::mutex> lock(g_optionsMutex);

            const MonitorSnapshot* match = nullptr;
            for (const auto& monitor : g_options.monitors) {
                if (point.x >= monitor.rect.left && point.x < monitor.rect.right && point.y >= monitor.rect.top && point.y < monitor.rect.bottom) {
                    match = &monitor;
                    break;
                }
            }

            if (!match)
                return std::string();

            return "general:workspace = " + std::to_string(match->workspace) + "\n" + "general:layout = " + match->layout + "\n" +
                   std::string("general:tiling = ") + (g_options.tiling ? "true" : "false");
        }

        if (request.rfind("setoption ", 0) == 0) {
            const std::string rest  = request.substr(10);
            const auto        space = rest.find(' ');
            if (space == std::string::npos)
                return "usage: setoption <key> <value>";

            const std::string key   = rest.substr(0, space);
            const std::string value = rest.substr(space + 1);

            if (key == "general:gaps_in" || key == "general:gaps_out" || key == "master:mcount" || key == "general:workspace") {
                char*      end    = nullptr;
                const long number = std::strtol(value.c_str(), &end, 10);
                if (end == value.c_str() || *end != '\0' || number < 0)
                    return "invalid number: " + value;

                const Option option = key == "general:gaps_in"    ? Option::GapsIn
                                      : key == "general:gaps_out" ? Option::GapsOut
                                      : key == "general:workspace" ? Option::Workspace
                                                                  : Option::MasterCount;
                PostMessageW(g_messageWindow, kMsgOption, static_cast<WPARAM>(option), static_cast<LPARAM>(number));
                return "ok";
            }

            if (key == "master:mfact") {
                char*       end   = nullptr;
                const float ratio = std::strtof(value.c_str(), &end);
                if (end == value.c_str() || *end != '\0' || ratio <= 0.f)
                    return "invalid ratio: " + value;
                PostMessageW(g_messageWindow, kMsgOption, static_cast<WPARAM>(Option::MasterRatio), static_cast<LPARAM>(ratio * 1000.f));
                return "ok";
            }

            if (key == "general:tiling") {
                const bool enabled = value == "true" || value == "1" || value == "yes" || value == "on";
                PostMessageW(g_messageWindow, kMsgOption, static_cast<WPARAM>(Option::Tiling), enabled ? 1 : 0);
                return "ok";
            }

            if (key == "general:layout") {
                long index = -1;
                if (value == "dwindle")
                    index = 0;
                else if (value == "master")
                    index = 1;
                else if (value == "monocle")
                    index = 2;
                if (index < 0)
                    return "unknown layout: " + value;
                PostMessageW(g_messageWindow, kMsgOption, static_cast<WPARAM>(Option::Layout), index);
                return "ok";
            }

            return "unknown option: " + key;
        }

        const auto dispatch = [](Command command, LPARAM argument = 0) {
            PostMessageW(g_messageWindow, kMsgDispatch, static_cast<WPARAM>(command), argument);
            return std::string("ok");
        };

        if (request.rfind("dispatch ", 0) == 0) {
            const std::string verb = request.substr(9);
            if (verb == "quit")
                return dispatch(Command::Quit);
            if (verb == "shell") {
                launchShell();
                return "ok";
            }
            if (verb == "toggle")
                return dispatch(Command::ToggleTiling);
            if (verb == "focusnext")
                return dispatch(Command::FocusNext);
            if (verb == "focusprev")
                return dispatch(Command::FocusPrev);
            if (verb == "layout dwindle")
                return dispatch(Command::LayoutDwindle);
            if (verb == "layout master")
                return dispatch(Command::LayoutMaster);
            if (verb == "layout monocle")
                return dispatch(Command::LayoutMonocle);
            if (verb == "layout next")
                return dispatch(Command::LayoutCycle);
            if (verb.rfind("workspace ", 0) == 0) {
                const int number = std::atoi(verb.c_str() + 10);
                if (number < 1 || number > 9)
                    return "invalid workspace: " + verb.substr(10);
                return dispatch(Command::WorkspaceSwitch, number);
            }
            if (verb.rfind("workspaceat ", 0) == 0) {
                const std::string rest   = verb.substr(12);
                const auto        first  = rest.find(' ');
                const auto        second = first == std::string::npos ? std::string::npos : rest.find(' ', first + 1);
                if (second == std::string::npos)
                    return "usage: workspaceat <n> <x> <y>";

                const int number = std::atoi(rest.substr(0, first).c_str());
                const int x      = std::atoi(rest.substr(first + 1, second - first - 1).c_str());
                const int y      = std::atoi(rest.substr(second + 1).c_str());
                if (number < 1 || number > 9)
                    return "invalid workspace: " + rest.substr(0, first);

                const WPARAM packed = (static_cast<WPARAM>(number) << 16) | static_cast<WPARAM>(Command::WorkspaceSwitchAt);
                PostMessageW(g_messageWindow, kMsgDispatch, packed, MAKELPARAM(x, y));
                return "ok";
            }
            if (verb.rfind("movetoworkspace ", 0) == 0) {
                const int number = std::atoi(verb.c_str() + 16);
                if (number < 1 || number > 9)
                    return "invalid workspace: " + verb.substr(16);
                return dispatch(Command::WorkspaceMove, number);
            }
            return "unknown dispatch: " + verb;
        }

        return "unknown command: " + request;
    });

    syncWorkspaces();
    applyLayout();

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    ipc.stop();

    removeTrayIcon();

    // Safety net: even if the loop ended without WM_DESTROY (a direct
    // PostQuitMessage), never leave the shell running or the desktop hidden.
    stopShell();
    stopBar();
    hw::platform::restoreShellSurface();

    // Never leave windows hidden if the process exits while other workspaces
    // are active (e.g. user quits with windows on workspaces 2..9).
    for (const auto id : g_hiddenByWorkspace) {
        const HWND hwnd = toHwnd(id);
        if (IsWindow(hwnd)) {
            ShowWindow(hwnd, SW_SHOWNORMAL);
            RemovePropW(hwnd, kWsPropName);
        }
    }
    g_hiddenByWorkspace.clear();

    for (const auto& [id, placement] : g_originalPlacement) {
        (void)placement;
        const HWND hwnd = toHwnd(id);
        if (IsWindow(hwnd)) {
            restoreWindowStyle(hwnd);
            RemovePropW(hwnd, kWsPropName);
        }
    }

    KillTimer(g_messageWindow, kConfigTimer);
    KillTimer(g_messageWindow, kAnimTimer);
    KillTimer(g_messageWindow, kShiftTimer);

    if (minimizeHook)
        UnhookWinEvent(minimizeHook);
    if (foregroundHook)
        UnhookWinEvent(foregroundHook);
    if (objectHook)
        UnhookWinEvent(objectHook);

    UnregisterHotKey(g_messageWindow, HK_QUIT);
    UnregisterHotKey(g_messageWindow, HK_TOGGLE_TILING);
    UnregisterHotKey(g_messageWindow, HK_FOCUS_NEXT);
    UnregisterHotKey(g_messageWindow, HK_FOCUS_PREV);
    UnregisterHotKey(g_messageWindow, HK_CYCLE_LAYOUT);
    UnregisterHotKey(g_messageWindow, HK_SHELL);
    UnregisterHotKey(g_messageWindow, HK_RESIZE_SHRINK);
    UnregisterHotKey(g_messageWindow, HK_RESIZE_GROW);
    UnregisterHotKey(g_messageWindow, HK_MASTER_INC);
    UnregisterHotKey(g_messageWindow, HK_MASTER_DEC);
    for (int i = 1; i <= 9; ++i) {
        UnregisterHotKey(g_messageWindow, HK_WORKSPACE_BASE + i);
        UnregisterHotKey(g_messageWindow, HK_MOVE_WORKSPACE_BASE + i);
    }

    ReleaseMutex(instanceMutex);
    CloseHandle(instanceMutex);

    hyprwin_host_stop();

    return 0;
}
