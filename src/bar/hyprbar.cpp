// hyprbar — the Hyprwin bar.
//
// A thin frontend: it owns no window-management state. Geometry and theme
// come from hyprwin.conf, live state (workspace, layout, tiling) comes from
// the IPC pipe, and every action it offers is a dispatch over that pipe.
// One bar window is created per monitor, each showing its own workspace.

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "api/HyprwinApi.h"
#include "core/Config.hpp"
#include "ipc/IpcClient.hpp"
#include "ui/AppLauncher.hpp"
#include "ui/ControlCenter.hpp"
#include "ui/Dock.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"
#include "ui/MusicPopup.hpp"
#include "ui/TrayPopup.hpp"

namespace {

constexpr wchar_t  kBarWindowClass[]  = L"HyprwinBarWindow"; // keep in sync with hyprwin/src/main.cpp
constexpr wchar_t  kCtrlWindowClass[] = L"HyprwinBarController";
constexpr UINT_PTR kTimerId           = 1;
constexpr UINT_PTR kFrameTimerId      = 2;
constexpr UINT_PTR kDisplayTimerId    = 3;
constexpr UINT     kTickMs            = 1000;
constexpr UINT     kMsgRecreate       = WM_APP + 1;
constexpr UINT     kMsgAppBar         = WM_APP + 2;
constexpr int      kWorkspaceCount    = 9;
constexpr ULONGLONG kQueryIntervalMs  = 700;

constexpr int CMD_SETTINGS = 1;
constexpr int CMD_TILING   = 2;
constexpr int CMD_LAYOUT   = 3;
constexpr int CMD_QUIT_BAR = 4;
constexpr int CMD_QUIT_ALL = 5;

std::wstring widen(const std::string& t) { return std::wstring(t.begin(), t.end()); }


int scale(int value, int dpi) {
    return MulDiv(value, dpi, 96);
}

// Per-monitor live state, refreshed over IPC. Nothing here is authoritative:
// the core owns it and this process only mirrors it.
struct Bar {
    HWND                              hwnd       = nullptr;
    HMONITOR                          monitor    = nullptr;
    hw::ui::Gui                       gui;
    bool                              frameTimer = false;
    bool                              appBarRegistered = false;
    RECT                              reservedRect{};
    int                               dpi        = 96;
    int                               workspace  = 1;
    std::string                       layout      = "dwindle";
    bool                              online      = false;
    int                               missedPolls = 0;
    ULONGLONG                         lastQuery   = 0;
    std::array<hw::ui::Rect, kWorkspaceCount>        workspaceRects{};
    std::array<std::vector<HWND>, kWorkspaceCount>   workspaceWindows{};
    std::map<HICON, ID2D1Bitmap*>                    iconBitmaps{};
    std::uint32_t                                    bitmapGen = 0;
    hw::ui::Rect                                     nowPlayingRect{};
    hw::ui::Rect                                     trayBtnRect{};
    hw::ui::Rect                                     controlBtnRect{};
};

std::vector<std::unique_ptr<Bar>> g_bars;
HWND                              g_ctrlHwnd = nullptr;
hw::ui::Dock                      g_dock;
hw::ui::ControlCenter             g_controlCenter;
hw::ui::MusicPopup                g_musicPopup;
hw::ui::TrayPopup                 g_trayPopup;
hw::ui::AppLauncher               g_appLauncher;
hw::Config                        g_config;
std::filesystem::file_time_type   g_configWriteTime{};
HINSTANCE                         g_instance = nullptr;

bool         g_tiling = true;
std::wstring g_title;
std::wstring g_clock;
std::wstring g_shortDate;
std::wstring g_nowPlaying;
HWND         g_mediaHwnd = nullptr;
bool         g_hasBattery = false;
int          g_batteryPct = 100;

void updateClock() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[16]{};
    swprintf(buffer, std::size(buffer), L"%02d:%02d", time.wHour, time.wMinute);
    g_clock = buffer;

    wchar_t dateBuf[48]{};
    if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &time, L"ddd dd MMM", dateBuf, static_cast<int>(std::size(dateBuf)), nullptr) > 0)
        g_shortDate = dateBuf;
    else
        g_shortDate.clear();

    SYSTEM_POWER_STATUS sps{};
    if (GetSystemPowerStatus(&sps) && sps.BatteryLifePercent <= 100) {
        g_hasBattery = (sps.BatteryFlag & 128) == 0;
        g_batteryPct = sps.BatteryLifePercent;
    } else {
        g_hasBattery = false;
    }
}

void updateTitle() {
    g_title.clear();

    const HWND foreground = GetForegroundWindow();
    if (!foreground)
        return;

    wchar_t className[64]{};
    GetClassNameW(foreground, className, static_cast<int>(std::size(className)));
    if (wcscmp(className, kBarWindowClass) == 0)
        return;

    wchar_t text[256]{};
    const int length = GetWindowTextW(foreground, text, static_cast<int>(std::size(text)));
    g_title.assign(text, static_cast<std::size_t>(std::max(0, length)));
}

// Detects active music/media playback across Spotify, official & unofficial
// YouTube Music desktop apps (th-ch/Pear, YTMD, PWAs), browser tabs, Cider,
// VLC, Tidal, MusicBee, foobar2000, etc. — even when minimized or on another workspace.
void updateNowPlaying() {
    struct Ctx {
        std::wstring song;
        HWND         hwnd = nullptr;
    } ctx;

    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<Ctx*>(lp);
            if (!c->song.empty())
                return TRUE;
            wchar_t title[256]{};
            const int len = GetWindowTextW(h, title, 256);
            if (len <= 0)
                return TRUE;
            std::wstring t(title, len);

            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            std::wstring exe;
            if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t buf[MAX_PATH]{};
                DWORD   sz = MAX_PATH;
                if (QueryFullProcessImageNameW(p, 0, buf, &sz))
                    exe = std::filesystem::path(buf).stem().wstring();
                CloseHandle(p);
            }
            for (auto& ch : exe)
                ch = static_cast<wchar_t>(towlower(ch));

            auto stripSuffix = [](std::wstring s, const wchar_t* suf) {
                const std::wstring sf(suf);
                if (s.size() > sf.size() && s.compare(s.size() - sf.size(), sf.size(), sf) == 0)
                    s.resize(s.size() - sf.size());
                return s;
            };

            const bool isYtmApp = exe.find(L"youtube") != std::wstring::npos || exe.find(L"ytm") != std::wstring::npos ||
                                  exe.find(L"pear") != std::wstring::npos || exe == L"cider" || exe == L"applemusic";

            if (isYtmApp) {
                std::wstring clean = stripSuffix(t, L" - YouTube Music");
                clean              = stripSuffix(clean, L" | YouTube Music");
                clean              = stripSuffix(clean, L" - YT Music");
                clean              = stripSuffix(clean, L" | YT Music");
                clean              = stripSuffix(clean, L" - Pear Desktop");
                clean              = stripSuffix(clean, L" | YouTube");
                if (!clean.empty() && clean != L"YouTube Music" && clean != L"YT Music" && clean != L"Pear Desktop" &&
                    clean != L"Cider" && clean != L"Apple Music") {
                    c->song = clean;
                    c->hwnd = h;
                    return FALSE;
                }
                return TRUE;
            }

            if (exe == L"spotify") {
                if (t != L"Spotify" && t != L"Spotify Free" && t != L"Spotify Premium" && t.find(L" - ") != std::wstring::npos) {
                    c->song = t;
                    c->hwnd = h;
                    return FALSE;
                }
                return TRUE;
            }
            if (exe == L"vlc" || exe == L"musicbee" || exe == L"tidal" || exe == L"foobar2000" || exe == L"aimp" || exe == L"deezer") {
                if (t.find(L" - ") != std::wstring::npos) {
                    c->song = t.substr(0, t.rfind(L" - "));
                    c->hwnd = h;
                    return FALSE;
                }
                return TRUE;
            }

            if (!IsWindowVisible(h))
                return TRUE;

            // Browser tabs & PWAs playing YouTube Music / YouTube / SoundCloud / Spotify Web
            for (const wchar_t* marker : {L" - YouTube Music", L" - YouTube", L" | SoundCloud", L" \u2022 Spotify", L" - Spotify"}) {
                if (const auto pos = t.find(marker); pos != std::wstring::npos && pos > 0) {
                    std::wstring clean = t.substr(0, pos);
                    if (clean != L"YouTube" && clean != L"YouTube Music" && clean != L"Spotify") {
                        c->song = clean;
                        c->hwnd = h;
                        return FALSE;
                    }
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (ctx.song.size() > 34)
        ctx.song = ctx.song.substr(0, 33) + L"\u2026";
    g_nowPlaying = std::move(ctx.song);
    g_mediaHwnd  = ctx.hwnd;
}

// Refreshes one bar's state from the core. The bar asks for the workspace and
// layout of its own monitor so a multi-monitor setup shows the right
// indicator, falling back to the global view if the core does not know the
// point (e.g. an older build).
// Real-time lock-free state read via shared memory (hyprwin_api.dll).
// Never touches the named pipe for reads, eliminating IPC disconnects and lag.
void queryCore(Bar& bar, bool /*force*/ = false) {
    HyprwinState st{};
    if (!hyprwin_client_read(&st)) {
        // Core may have started after the bar: attempt instant reconnect.
        if (!hyprwin_client_connect() || !hyprwin_client_read(&st)) {
            if (++bar.missedPolls >= 5) {
                bar.online    = false;
                bar.workspace = 1;
                bar.layout    = "-";
            }
            return;
        }
    }

    bar.missedPolls = 0;
    bar.online      = true;
    if (st.workspace >= 1 && st.workspace <= kWorkspaceCount)
        bar.workspace = st.workspace;
    if (st.layout[0])
        bar.layout = st.layout;
    g_tiling = (st.tiling != 0);

    // Keep theme colors synced in real time from shared memory.
    g_config.theme.bg        = st.themeBg;
    g_config.theme.fg        = st.themeFg;
    g_config.theme.accent    = st.themeAccent;
    g_config.theme.barBg     = st.themeBarBg;
    g_config.theme.barFg     = st.themeBarFg;
    g_config.theme.barActive = st.themeBarActive;

    // Populate per-workspace window lists for app-icon badges on the bar.
    for (auto& list : bar.workspaceWindows)
        list.clear();
    const uint32_t count = std::min<uint32_t>(st.windowCount, HYPRWIN_MAX_TRACKED);
    for (uint32_t i = 0; i < count; ++i) {
        const int ws = st.windowWorkspaces[i];
        if (ws >= 1 && ws <= kWorkspaceCount) {
            const HWND h = reinterpret_cast<HWND>(static_cast<std::uintptr_t>(st.windowHwnds[i]));
            if (IsWindow(h))
                bar.workspaceWindows[ws - 1].push_back(h);
        }
    }
}

void clearBarBitmaps(Bar& bar) {
    for (auto& [k, b] : bar.iconBitmaps) {
        if (b)
            b->Release();
    }
    bar.iconBitmaps.clear();
}

HICON fetchBarWindowIcon(HWND h) {
    HICON icon = nullptr;
    SendMessageTimeoutW(h, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 25, reinterpret_cast<PDWORD_PTR>(&icon));
    if (!icon)
        icon = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICONSM));
    if (!icon)
        SendMessageTimeoutW(h, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 25, reinterpret_cast<PDWORD_PTR>(&icon));
    if (!icon)
        icon = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICON));
    return icon;
}

ID2D1Bitmap* barBitmapForIcon(Bar& bar, HICON hicon) {
    if (!hicon || !bar.gui.rt())
        return nullptr;
    if (bar.bitmapGen != bar.gui.targetGen()) {
        clearBarBitmaps(bar);
        bar.bitmapGen = bar.gui.targetGen();
    }
    if (auto it = bar.iconBitmaps.find(hicon); it != bar.iconBitmaps.end())
        return it->second;

    constexpr int kSz = 16;
    BITMAPINFO    bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = kSz;
    bmi.bmiHeader.biHeight      = -kSz;
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void*   bits   = nullptr;
    HDC     screen = GetDC(nullptr);
    HDC     memDC  = CreateCompatibleDC(screen);
    HBITMAP dib    = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old    = SelectObject(memDC, dib);
    if (bits)
        std::memset(bits, 0, kSz * kSz * 4);
    DrawIconEx(memDC, 0, 0, hicon, kSz, kSz, 0, nullptr, DI_NORMAL);

    ID2D1Bitmap* bmp = nullptr;
    if (bits) {
        D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        bar.gui.rt()->CreateBitmap(D2D1::SizeU(kSz, kSz), bits, kSz * 4, props, &bmp);
    }

    SelectObject(memDC, old);
    DeleteObject(dib);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screen);

    if (bmp)
        bar.iconBitmaps[hicon] = bmp;
    return bmp;
}

UINT appBarEdge() {
    if (g_config.barEdge == "bottom") return ABE_BOTTOM;
    if (g_config.barEdge == "left")   return ABE_LEFT;
    if (g_config.barEdge == "right")  return ABE_RIGHT;
    return ABE_TOP;
}

void registerAppBar(Bar& bar) {
    if (bar.appBarRegistered || !bar.hwnd)
        return;
    APPBARDATA abd{};
    abd.cbSize           = sizeof(abd);
    abd.hWnd             = bar.hwnd;
    abd.uCallbackMessage = kMsgAppBar;
    if (SHAppBarMessage(ABM_NEW, &abd))
        bar.appBarRegistered = true;
}

void unregisterAppBar(Bar& bar) {
    if (!bar.appBarRegistered || !bar.hwnd)
        return;
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    abd.hWnd   = bar.hwnd;
    SHAppBarMessage(ABM_REMOVE, &abd);
    bar.appBarRegistered = false;
    bar.reservedRect     = {};
}

RECT barRectFor(const Bar& bar) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(bar.monitor, &info))
        return {};

    // Start from rcMonitor: ABM_QUERYPOS negotiates around the Windows taskbar
    // (when visible) and around other AppBars automatically, and docks flush
    // to the monitor edge when the taskbar is hidden.
    const RECT monitor = info.rcMonitor;
    const int  size    = scale(g_config.barSize + 4, bar.dpi);

    if (g_config.barEdge == "bottom")
        return RECT{monitor.left, monitor.bottom - size, monitor.right, monitor.bottom};
    if (g_config.barEdge == "left")
        return RECT{monitor.left, monitor.top, monitor.left + size, monitor.bottom};
    if (g_config.barEdge == "right")
        return RECT{monitor.right - size, monitor.top, monitor.right, monitor.bottom};
    return RECT{monitor.left, monitor.top, monitor.right, monitor.top + size};
}

bool monitorHasFullscreenApp(HMONITOR monitor) {
    const HWND fg = GetForegroundWindow();
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg))
        return false;
    if (GetWindowTextLengthW(fg) == 0)
        return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST) != monitor)
        return false;

    wchar_t cls[64]{};
    GetClassNameW(fg, cls, static_cast<int>(std::size(cls)));
    static const wchar_t* const kIgnore[] = {
        L"Progman", L"WorkerW", L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"Windows.UI.Core.CoreWindow",
        L"HyprwinBarWindow", L"HyprwinShellWindow", L"HyprwinSearchWindow", L"HyprwinDockWindow",
        L"HyprwinControlCenterWindow", L"HyprwinMusicPopupWindow", L"HyprwinTrayPopupWindow",
        L"HyprwinDesktopDrawerWindow", L"HyprwinGuideCardWindow", L"HyprwinClockWindow", L"HyprwinAppLauncherWindow",
    };
    for (const wchar_t* ign : kIgnore) {
        if (wcscmp(cls, ign) == 0)
            return false;
    }

    RECT        wr{};
    MONITORINFO mi{sizeof(mi)};
    if (!GetWindowRect(fg, &wr) || !GetMonitorInfoW(monitor, &mi))
        return false;

    const RECT& m = mi.rcMonitor;
    const bool  coversMonitor = wr.left <= m.left + 2 && wr.top <= m.top + 2 && wr.right >= m.right - 2 && wr.bottom >= m.bottom - 2;
    if (!coversMonitor)
        return false;

    const LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    return (style & WS_CAPTION) != WS_CAPTION || (style & WS_POPUP) != 0;
}

void focusMediaPlayer() {
    if (!g_mediaHwnd || !IsWindow(g_mediaHwnd))
        return;

    if (IsIconic(g_mediaHwnd))
        ShowWindow(g_mediaHwnd, SW_RESTORE);
    else if (!IsWindowVisible(g_mediaHwnd))
        ShowWindow(g_mediaHwnd, SW_SHOW);

    const HWND  curFg   = GetForegroundWindow();
    const DWORD curTid  = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
    const DWORD dstTid  = GetWindowThreadProcessId(g_mediaHwnd, nullptr);
    const DWORD selfTid = GetCurrentThreadId();

    bool attCur = false, attDst = false;
    if (curTid && curTid != selfTid)
        attCur = AttachThreadInput(selfTid, curTid, TRUE) != FALSE;
    if (dstTid && dstTid != selfTid && dstTid != curTid)
        attDst = AttachThreadInput(selfTid, dstTid, TRUE) != FALSE;

    BringWindowToTop(g_mediaHwnd);
    SetForegroundWindow(g_mediaHwnd);

    if (attDst)
        AttachThreadInput(selfTid, dstTid, FALSE);
    if (attCur)
        AttachThreadInput(selfTid, curTid, FALSE);
}

void sendMediaKey(WORD vk) {
    INPUT inputs[2]{};
    inputs[0].type       = INPUT_KEYBOARD;
    inputs[0].ki.wVk     = vk;
    inputs[1].type       = INPUT_KEYBOARD;
    inputs[1].ki.wVk     = vk;
    inputs[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
}

void applyBarDwmStyle(HWND hwnd) {
    if (!hwnd)
        return;
    const DWORD    round  = 2; // DWMWCP_ROUND
    const COLORREF border = RGB((g_config.theme.barActive >> 16) & 0xFF, (g_config.theme.barActive >> 8) & 0xFF,
                                g_config.theme.barActive & 0xFF);
    DwmSetWindowAttribute(hwnd, 33, &round, sizeof(round));
    DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
}

void positionBar(Bar& bar) {
    if (monitorHasFullscreenApp(bar.monitor)) {
        if (IsWindowVisible(bar.hwnd))
            ShowWindow(bar.hwnd, SW_HIDE);
        return;
    }
    if (!IsWindowVisible(bar.hwnd))
        ShowWindow(bar.hwnd, SW_SHOWNA);

    RECT target = barRectFor(bar);
    if (bar.appBarRegistered) {
        const bool sameRequest = bar.reservedRect.left == target.left && bar.reservedRect.top == target.top &&
                                 bar.reservedRect.right == target.right && bar.reservedRect.bottom == target.bottom;
        if (!sameRequest) {
            const int  size = scale(g_config.barSize, bar.dpi);
            const HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            const bool taskbarHidden = g_config.shellHideTaskbar || (taskbar && !IsWindowVisible(taskbar));

            APPBARDATA abd{};
            abd.cbSize = sizeof(abd);
            abd.hWnd   = bar.hwnd;
            abd.uEdge  = appBarEdge();
            abd.rc     = target;
            SHAppBarMessage(ABM_QUERYPOS, &abd);

            // When the Windows taskbar is hidden, Explorer may still hold its
            // bottom strip in the AppBar stack; pin to the monitor edge so no
            // residual empty band remains under the bar.
            if (taskbarHidden && abd.uEdge == ABE_BOTTOM) {
                abd.rc.bottom = target.bottom;
                abd.rc.top    = target.bottom - size;
            } else if (abd.uEdge == ABE_TOP) {
                abd.rc.bottom = abd.rc.top + size;
            } else if (abd.uEdge == ABE_BOTTOM) {
                abd.rc.top = abd.rc.bottom - size;
            } else if (abd.uEdge == ABE_LEFT) {
                abd.rc.right = abd.rc.left + size;
            } else if (abd.uEdge == ABE_RIGHT) {
                abd.rc.left = abd.rc.right - size;
            }

            SHAppBarMessage(ABM_SETPOS, &abd);
            bar.reservedRect = target;
            target           = abd.rc;
        } else {
            return;
        }
    }

    // Float the bar with small margins so rounded corners are clearly visible
    // (Hyprland/Waybar aesthetic) while the AppBar still reserves the full edge.
    const int marginX = scale(8, bar.dpi);
    const int marginY = scale(4, bar.dpi);
    const bool horiz  = g_config.barEdge == "top" || g_config.barEdge == "bottom";
    RECT visual       = target;
    if (horiz) {
        visual.left  += marginX;
        visual.right -= marginX;
        if (g_config.barEdge == "top") {
            visual.top    += marginY;
            visual.bottom += marginY;
        } else {
            visual.top    -= marginY;
            visual.bottom -= marginY;
        }
    } else {
        visual.top    += marginX;
        visual.bottom -= marginX;
        if (g_config.barEdge == "left") {
            visual.left  += marginY;
            visual.right += marginY;
        } else {
            visual.left  -= marginY;
            visual.right -= marginY;
        }
    }

    RECT current{};
    if (GetWindowRect(bar.hwnd, &current) && current.left == visual.left && current.top == visual.top &&
        current.right == visual.right && current.bottom == visual.bottom)
        return;

    SetWindowPos(bar.hwnd, HWND_TOPMOST, visual.left, visual.top, visual.right - visual.left, visual.bottom - visual.top, SWP_NOACTIVATE);
    applyBarDwmStyle(bar.hwnd);
}

void paint(Bar& bar) {
    PAINTSTRUCT paintStruct{};
    BeginPaint(bar.hwnd, &paintStruct);
    EndPaint(bar.hwnd, &paintStruct);

    using namespace hw::ui;
    auto&       g  = bar.gui;
    const auto& th = g_config.theme;
    g.tk           = tokensFromTheme(th);
    const Color bg = rgb(th.barBg), fg = rgb(th.barFg), accent = rgb(th.barActive);
    g.tk.bgBase = bg;
    if (!g.begin())
        return;

    const float W = g.width(), H = g.height();
    const bool  vertical = H > W;
    const float pad      = 6.f;
    const Color dim      = mix(bg, fg, 0.4f);

    if (!vertical) {
        // --- Left: short date + time (Hyprland Hall-of-Fame style) ---
        const std::wstring dtLabel = g_shortDate.empty() ? g_clock : (g_shortDate + L"  " + g_clock);
        g.text({pad + 6.f, 0.f, 165.f, H}, dtLabel, fg, type::caption + 1, true, 0);

        // --- Center: workspace dots + real app icons inside occupied workspace pills ---
        std::array<float, kWorkspaceCount> wsWidths{};
        float                              clusterW = 0.f;
        const float                        wsGap    = 4.f;
        for (int i = 0; i < kWorkspaceCount; ++i) {
            const bool active   = bar.online && (i + 1 == bar.workspace);
            const int  nApps    = static_cast<int>(bar.workspaceWindows[i].size());
            const int  shownApp = std::min(nApps, 4);
            if (shownApp > 0) {
                wsWidths[i] = 18.f + shownApp * 17.f + (nApps > 4 ? 14.f : 4.f);
            } else {
                wsWidths[i] = active ? 22.f : 14.f;
            }
            clusterW += wsWidths[i] + (i + 1 < kWorkspaceCount ? wsGap : 0.f);
        }

        const float startX = (W - clusterW) * 0.5f;
        float       wx     = startX;
        for (int i = 0; i < kWorkspaceCount; ++i) {
            const Rect hitR{wx, 0.f, wsWidths[i], H};
            bar.workspaceRects[i] = hitR;

            const bool  active   = bar.online && (i + 1 == bar.workspace);
            const auto& winList  = bar.workspaceWindows[i];
            const int   nApps    = static_cast<int>(winList.size());
            const int   shownApp = std::min(nApps, 4);
            const float a        = g.anim(i, active ? 1.f : 0.f);
            const float h        = g.anim(50 + i, g.hit(hitR) ? 1.f : 0.f);

            if (shownApp > 0) {
                const Rect pill{hitR.x, 3.f, hitR.w, H - 6.f};
                const Color pillBg = active ? withAlpha(accent, 0.28f) : withAlpha(fg, 0.08f + 0.10f * h);
                g.fill(pill, pillBg, radius::sm);
                if (active)
                    g.stroke(pill, withAlpha(accent, 0.85f), radius::sm, 1.1f);

                g.text({pill.x + 2.f, pill.y, 14.f, pill.h}, std::to_wstring(i + 1), active ? accent : fg, type::caption - 0.5f, active, 1);

                float ix = pill.x + 17.f;
                const float iconSz = 14.f;
                const float iy     = pill.y + (pill.h - iconSz) * 0.5f;
                for (int k = 0; k < shownApp; ++k) {
                    if (ID2D1Bitmap* bmp = barBitmapForIcon(bar, fetchBarWindowIcon(winList[k]))) {
                        const D2D1_RECT_F dest{ix, iy, ix + iconSz, iy + iconSz};
                        g.rt()->DrawBitmap(bmp, dest, active ? 1.f : 0.78f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    } else {
                        g.icon({ix, iy, iconSz, iconSz}, fluent::kWindow, active ? accent : fg, 12.f);
                    }
                    ix += 17.f;
                }
                if (nApps > 4)
                    g.text({ix - 2.f, pill.y, 16.f, pill.h}, L"+" + std::to_wstring(nApps - 4), fg, type::caption - 1.5f, false, 0);
            } else {
                const float dotW = 7.f + 9.f * a + 1.5f * h;
                const float dotH = 7.f + 1.f * a + 1.f * h;
                const float cx   = hitR.x + hitR.w * 0.5f;
                const float cy   = H * 0.5f;
                const Rect  dot{cx - dotW * 0.5f, cy - dotH * 0.5f, dotW, dotH};
                if (a > 0.05f)
                    g.fill(dot, mix(fg, accent, a), dotH * 0.5f);
                else
                    g.stroke(dot, mix(dim, fg, 0.45f + 0.55f * h), dotH * 0.5f, 1.3f);
            }

            wx += wsWidths[i] + wsGap;
        }

        // --- Right: [♪ Now Playing]  [🔋 %]  [Control Center button] ---
        float rightX = W - pad - 4.f;

        // Control Center toggle pill
        const Rect ccR{rightX - 30.f, 3.f, 30.f, H - 6.f};
        bar.controlBtnRect = ccR;
        const bool  ccOpen = g_controlCenter.isVisible();
        const float cch    = g.anim(90, (g.hit(ccR) || ccOpen) ? 1.f : 0.f);
        g.fill(ccR, withAlpha(accent, ccOpen ? 0.28f : (0.16f * cch)), radius::sm);
        g.icon(ccR, fluent::kOptions, mix(fg, accent, ccOpen ? 1.f : cch), 15.f);
        rightX = ccR.x - 4.f;

        // Background Apps / Tray toggle pill
        const Rect trR{rightX - 28.f, 3.f, 28.f, H - 6.f};
        bar.trayBtnRect = trR;
        const bool  trOpen = g_trayPopup.isVisible();
        const float trh    = g.anim(91, (g.hit(trR) || trOpen) ? 1.f : 0.f);
        g.fill(trR, withAlpha(accent, trOpen ? 0.28f : (0.16f * trh)), radius::sm);
        g.icon(trR, fluent::kApps, mix(fg, accent, trOpen ? 1.f : trh), 14.f);
        rightX = trR.x - 6.f;

        // Battery indicator (laptops)
        if (g_hasBattery) {
            const Rect batR{rightX - 58.f, 0.f, 58.f, H};
            g.icon({batR.x, 0.f, 18.f, H}, fluent::kBattery, accent, 14.f);
            g.text({batR.x + 20.f, 0.f, 38.f, H}, std::to_wstring(g_batteryPct) + L"%", fg, type::caption, false, 0);
            rightX = batR.x - 10.f;
        }

        // Live Now Playing pill (clickable -> focuses player; clipped strictly inside pill!)
        bar.nowPlayingRect = {};
        if (!g_nowPlaying.empty()) {
            const float maxNp = rightX - (startX + clusterW + 16.f);
            const float npW   = std::min(210.f, std::max(96.f, static_cast<float>(g_nowPlaying.size()) * 6.8f + 34.f));
            if (maxNp >= 96.f) {
                const float finalW = std::min(npW, maxNp);
                const Rect  np{rightX - finalW, 3.f, finalW, H - 6.f};
                bar.nowPlayingRect = np;
                const float nph    = g.anim(95, g.hit(np) ? 1.f : 0.f);
                g.fill(np, withAlpha(accent, 0.12f + 0.10f * nph), radius::sm);
                g.icon({np.x + 4.f, np.y, 18.f, np.h}, fluent::kMusicNote, accent, 13.f);
                const Rect textClip{np.x + 24.f, np.y, np.w - 30.f, np.h};
                g.pushClip(textClip);
                g.text(textClip, g_nowPlaying, fg, type::caption, false, 0);
                g.popClip();
            }
        }
    } else {
        // Vertical bar: stacked workspace dots
        const float button = 24.f, step = button + 2.f;
        float       cursor = pad;
        for (int i = 0; i < kWorkspaceCount; ++i) {
            const Rect r{pad, cursor, W - 2 * pad, button};
            bar.workspaceRects[i] = r;
            const bool  active    = bar.online && (i + 1 == bar.workspace);
            const float a         = g.anim(i, active ? 1.f : 0.f);
            g.circle(W * 0.5f, r.y + r.h * 0.5f, 4.f + 2.f * a, mix(dim, accent, a));
            cursor += step;
        }
        bar.nowPlayingRect = {};
        bar.trayBtnRect    = {};
        bar.controlBtnRect = {};
    }

    const bool again = g.end();
    if (again && !bar.frameTimer) {
        SetTimer(bar.hwnd, kFrameTimerId, 16, nullptr);
        bar.frameTimer = true;
    } else if (!again && bar.frameTimer) {
        KillTimer(bar.hwnd, kFrameTimerId);
        bar.frameTimer = false;
    }
}

void refreshAll() {
    updateTitle();
    for (const auto& bar : g_bars) {
        queryCore(*bar, true);
        InvalidateRect(bar->hwnd, nullptr, FALSE);
    }
}

void onClick(const Bar& bar, int x, int y) {
    const float s = bar.gui.scale();
    const float fx = x / s, fy = y / s;

    for (int i = 0; i < kWorkspaceCount; ++i) {
        if (bar.workspaceRects[i].contains(fx, fy)) {
            POINT screen{x, y};
            ClientToScreen(bar.hwnd, &screen);
            hw::ipc::send("dispatch workspaceat " + std::to_string(i + 1) + " " + std::to_string(screen.x) + " " + std::to_string(screen.y));
            refreshAll();
            return;
        }
    }

    if (bar.controlBtnRect.contains(fx, fy)) {
        g_musicPopup.hideImmediate();
        g_trayPopup.hide();
        g_controlCenter.setNowPlaying(g_nowPlaying);
        g_controlCenter.toggle(bar.monitor);
        InvalidateRect(bar.hwnd, nullptr, FALSE);
        return;
    }

    if (bar.trayBtnRect.contains(fx, fy)) {
        g_controlCenter.hide();
        g_musicPopup.hideImmediate();
        g_trayPopup.toggle(bar.monitor);
        InvalidateRect(bar.hwnd, nullptr, FALSE);
        return;
    }

    if (bar.nowPlayingRect.contains(fx, fy)) {
        g_controlCenter.hide();
        g_trayPopup.hide();
        POINT anchor{static_cast<int>((bar.nowPlayingRect.x + bar.nowPlayingRect.w * 0.5f) * s), 0};
        ClientToScreen(bar.hwnd, &anchor);
        g_musicPopup.setNowPlaying(g_nowPlaying);
        g_musicPopup.toggle(bar.monitor, anchor.x);
        InvalidateRect(bar.hwnd, nullptr, FALSE);
        return;
    }
}

void launchSettings() {
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, static_cast<int>(std::size(module)));
    std::wstring path(module);
    if (const auto slash = path.find_last_of(L"\\/"); slash != std::wstring::npos)
        path.resize(slash + 1);
    path += L"hyprwin-settings.exe";

    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void showMenu(Bar& bar) {
    POINT cursor{};
    GetCursorPos(&cursor);

    const HMENU menu = CreatePopupMenu();
    if (!menu)
        return;

    AppendMenuW(menu, MF_STRING, CMD_SETTINGS, L"Hyprwin Settings");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_tiling ? MF_CHECKED : 0), CMD_TILING, L"Tiling");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, CMD_QUIT_BAR, L"Quit bar");
    AppendMenuW(menu, MF_STRING, CMD_QUIT_ALL, L"Quit Hyprwin");

    // A WS_EX_NOACTIVATE window cannot come to the foreground, and
    // TrackPopupMenu needs one to dismiss itself correctly. Temporarily
    // allow activation and restore the style afterwards.
    const LONG_PTR style = GetWindowLongPtrW(bar.hwnd, GWL_EXSTYLE);
    SetWindowLongPtrW(bar.hwnd, GWL_EXSTYLE, style & ~WS_EX_NOACTIVATE);
    SetForegroundWindow(bar.hwnd);
    const UINT choice = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, cursor.x, cursor.y, 0, bar.hwnd, nullptr);
    PostMessageW(bar.hwnd, WM_NULL, 0, 0);
    SetWindowLongPtrW(bar.hwnd, GWL_EXSTYLE, style);
    DestroyMenu(menu);

    switch (choice) {
        case CMD_SETTINGS: launchSettings(); break;
        case CMD_TILING: hw::ipc::send("dispatch toggle"); refreshAll(); break;
        case CMD_LAYOUT: hw::ipc::send("dispatch layout next"); refreshAll(); break;
        case CMD_QUIT_BAR: PostQuitMessage(0); break;
        case CMD_QUIT_ALL: hw::ipc::send("dispatch quit"); break;
        default: break;
    }
}

std::vector<HMONITOR> listMonitors() {
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
                            reinterpret_cast<std::vector<HMONITOR>*>(data)->push_back(monitor);
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&monitors));
    return monitors;
}

void createBar(HMONITOR monitor) {
    auto    bar     = std::make_unique<Bar>();
    bar->monitor    = monitor;
    const RECT initial = barRectFor(*bar);

    bar->hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, kBarWindowClass, L"Hyprbar", WS_POPUP, initial.left,
                                initial.top, initial.right - initial.left, initial.bottom - initial.top, nullptr, nullptr, g_instance, bar.get());
    if (!bar->hwnd)
        return;

    bar->dpi  = GetDpiForWindow(bar->hwnd);
    bar->gui.init(bar->hwnd);
    bar->gui.resize();
    {
        BOOL anim = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
        bar->gui.reduceMotion = !anim;
    }
    SetTimer(bar->hwnd, kTimerId, kTickMs, nullptr);

    registerAppBar(*bar);
    positionBar(*bar); // re-run now that the real DPI is known and AppBar is registered
    queryCore(*bar);

    // WS_POPUP without WS_VISIBLE stays hidden: positionBar() only moves the
    // window (SWP_NOACTIVATE, no SWP_SHOWWINDOW), so show it explicitly here.
    ShowWindow(bar->hwnd, SW_SHOWNA);

    g_bars.push_back(std::move(bar));
}

void destroyBars() {
    for (const auto& bar : g_bars) {
        clearBarBitmaps(*bar);
        if (bar->hwnd && IsWindow(bar->hwnd)) {
            KillTimer(bar->hwnd, kTimerId);
            KillTimer(bar->hwnd, kFrameTimerId);
            unregisterAppBar(*bar);
            // Clear GWLP_USERDATA before DestroyWindow so late messages never dereference a freed Bar.
            SetWindowLongPtrW(bar->hwnd, GWLP_USERDATA, 0);
            DestroyWindow(bar->hwnd);
        }
    }
    g_bars.clear();
}

void scheduleDisplayRebuild() {
    if (g_ctrlHwnd)
        SetTimer(g_ctrlHwnd, kDisplayTimerId, 350, nullptr);
}

void recreateBars() {
    destroyBars();

    if (!g_config.barEnabled)
        return;

    for (const HMONITOR monitor : listMonitors())
        createBar(monitor);
}

void reloadConfigIfChanged() {
    std::error_code          error;
    const auto               writeTime = std::filesystem::last_write_time(L"hyprwin.conf", error);
    if (error || writeTime == g_configWriteTime)
        return;

    const bool        previousEnabled = g_config.barEnabled;
    const std::string previousEdge    = g_config.barEdge;
    const int         previousSize    = g_config.barSize;

    g_config          = hw::loadConfig(L"hyprwin.conf");
    g_configWriteTime = writeTime;

    if (g_config.barEnabled != previousEnabled || (g_config.barEnabled && (g_config.barEdge != previousEdge || g_config.barSize != previousSize)))
        recreateBars();

    for (const auto& bar : g_bars)
        positionBar(*bar);
    g_dock.setConfig(g_config);
    g_controlCenter.setConfig(g_config);
    g_musicPopup.setConfig(g_config);
    g_trayPopup.setConfig(g_config);
    g_appLauncher.setConfig(g_config);
}

void onTick() {
    static int tickCount = 0;
    ++tickCount;

    const std::wstring prevClock      = g_clock;
    const std::wstring prevDate       = g_shortDate;
    const std::wstring prevTitle      = g_title;
    const std::wstring prevNowPlaying = g_nowPlaying;
    const int          prevBattery    = g_batteryPct;
    const bool         prevHasBattery = g_hasBattery;

    reloadConfigIfChanged();
    updateClock();
    updateTitle();

    // Battery optimization: poll media player windows every 2s when popups are closed
    // (1s when MusicPopup or ControlCenter is open for snappy updates).
    if ((tickCount % 2 == 0) || g_musicPopup.isVisible() || g_controlCenter.isVisible()) {
        updateNowPlaying();
        g_controlCenter.setNowPlaying(g_nowPlaying);
        g_musicPopup.setNowPlaying(g_nowPlaying);
    }

    const bool textChanged = (g_clock != prevClock || g_shortDate != prevDate || g_title != prevTitle ||
                              g_nowPlaying != prevNowPlaying || g_batteryPct != prevBattery || g_hasBattery != prevHasBattery);

    for (const auto& bar : g_bars) {
        const int         prevWs     = bar->workspace;
        const bool        prevOnline = bar->online;
        const std::size_t prevWinCnt = bar->workspaceWindows[static_cast<std::size_t>(std::clamp(bar->workspace - 1, 0, kWorkspaceCount - 1))].size();

        queryCore(*bar);
        positionBar(*bar);

        const std::size_t curWinCnt = bar->workspaceWindows[static_cast<std::size_t>(std::clamp(bar->workspace - 1, 0, kWorkspaceCount - 1))].size();
        if (textChanged || bar->workspace != prevWs || bar->online != prevOnline || curWinCnt != prevWinCnt)
            InvalidateRect(bar->hwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK barWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* bar = reinterpret_cast<Bar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (message) {
        case WM_NCCREATE: {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            bar          = static_cast<Bar*>(create->lpCreateParams);
            bar->hwnd    = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(bar));
            return TRUE;
        }
        case WM_PAINT:
            if (bar)
                paint(*bar);
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_SIZE:
            if (bar)
                bar->gui.resize();
            return 0;
        case WM_MOUSEMOVE:
            if (bar) {
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
                bar->gui.mx = GET_X_LPARAM(lParam) / bar->gui.scale();
                bar->gui.my = GET_Y_LPARAM(lParam) / bar->gui.scale();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSELEAVE:
            if (bar) {
                bar->gui.mx = bar->gui.my = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (bar)
                onClick(*bar, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            return 0;
        case WM_MOUSEWHEEL:
            if (bar) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                if (delta > 0) sendMediaKey(VK_VOLUME_UP);
                else if (delta < 0) sendMediaKey(VK_VOLUME_DOWN);
            }
            return 0;
        case WM_RBUTTONUP:
            if (bar)
                showMenu(*bar);
            return 0;
        case WM_TIMER:
            if (wParam == kTimerId) {
                onTick();
                return 0;
            }
            if (wParam == kFrameTimerId) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        case WM_DISPLAYCHANGE:
            // Debounce display hot-plugs on the persistent controller window so
            // bars are never destroyed from inside their own WndProc.
            scheduleDisplayRebuild();
            return 0;
        case kMsgRecreate:
            scheduleDisplayRebuild();
            return 0;
        case kMsgAppBar:
            if (bar) {
                if (wParam == ABN_POSCHANGED) {
                    bar->reservedRect = {};
                    positionBar(*bar);
                } else if (wParam == ABN_FULLSCREENAPP) {
                    ShowWindow(bar->hwnd, lParam ? SW_HIDE : SW_SHOWNA);
                }
            }
            return 0;
        case WM_DESTROY:
            if (bar)
                unregisterAppBar(*bar);
            return 0;
        default: break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK ctrlWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_DISPLAYCHANGE) {
        scheduleDisplayRebuild();
        return 0;
    }
    if (message == WM_TIMER && wParam == kDisplayTimerId) {
        KillTimer(hwnd, kDisplayTimerId);
        g_controlCenter.hide();
        g_musicPopup.hideImmediate();
        g_trayPopup.hide();
        g_appLauncher.onDisplayChange();
        g_dock.onDisplayChange();
        recreateBars();
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    g_instance = instance;
    g_config   = hw::loadConfig(L"hyprwin.conf");

    std::error_code          configError;
    g_configWriteTime = std::filesystem::last_write_time(L"hyprwin.conf", configError);

    updateClock();
    updateTitle();

    WNDCLASSEXW windowClass{};
    windowClass.cbSize        = sizeof(windowClass);
    windowClass.lpfnWndProc   = barWindowProc;
    windowClass.hInstance     = instance;
    windowClass.lpszClassName = kBarWindowClass;
    windowClass.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&windowClass))
        return 1;

    WNDCLASSEXW ctrlClass{};
    ctrlClass.cbSize        = sizeof(ctrlClass);
    ctrlClass.lpfnWndProc   = ctrlWindowProc;
    ctrlClass.hInstance     = instance;
    ctrlClass.lpszClassName = kCtrlWindowClass;
    if (RegisterClassExW(&ctrlClass))
        g_ctrlHwnd = CreateWindowExW(0, kCtrlWindowClass, L"HyprbarCtrl", 0, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);

    recreateBars();
    updateNowPlaying();

    // Floating macOS-style expandable Dock (auto-reveals on bottom edge or when all windows are minimized).
    g_dock.onOpenApps = []() { g_appLauncher.toggle(); };
    g_dock.onOpenSettings = []() { launchSettings(); };
    g_dock.create(instance);
    g_dock.setConfig(g_config);

    // Floating Hyprland-style Control Center (Wi-Fi, Bluetooth, Battery, Sliders, Music, Power).
    g_controlCenter.onMediaKey    = [](WORD vk) { sendMediaKey(vk); };
    g_controlCenter.onFocusPlayer = []() { focusMediaPlayer(); };
    g_controlCenter.create(instance);
    g_controlCenter.setConfig(g_config);
    g_controlCenter.setNowPlaying(g_nowPlaying);

    // Animated floating Music Player mini-card (toggled from Now Playing pill).
    g_musicPopup.onMediaKey    = [](WORD vk) { sendMediaKey(vk); };
    g_musicPopup.onFocusPlayer = []() { focusMediaPlayer(); };
    g_musicPopup.create(instance);
    g_musicPopup.setConfig(g_config);
    g_musicPopup.setNowPlaying(g_nowPlaying);

    // Background Apps / Tray popup (toggled from tray icon on hyprbar).
    g_trayPopup.create(instance);
    g_trayPopup.setConfig(g_config);

    // macOS Launchpad-style visual App Drawer (toggled from Dock Apps button).
    g_appLauncher.create(instance);
    g_appLauncher.setConfig(g_config);
    {
        BOOL anim = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
        g_dock.setReduceMotion(!anim);
        g_controlCenter.setReduceMotion(!anim);
        g_musicPopup.setReduceMotion(!anim);
        g_appLauncher.setReduceMotion(!anim);
    }

    // Real-time refresh: the core signals every state change through the
    // shared API. Re-checks the event handle on each loop so reconnects are instant.
    hyprwin_client_connect();

    MSG message{};
    for (;;) {
        HANDLE      apiEvent      = static_cast<HANDLE>(hyprwin_client_event());
        const DWORD apiEventCount = apiEvent ? 1 : 0;
        const DWORD wait          = MsgWaitForMultipleObjectsEx(apiEventCount, &apiEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (apiEventCount && wait == WAIT_OBJECT_0) {
            refreshAll();
            continue;
        }

        if (wait != WAIT_OBJECT_0 + apiEventCount)
            break;

        bool quit = false;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit = true;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (quit)
            break;
    }

    hyprwin_client_disconnect();
    g_appLauncher.destroy();
    g_trayPopup.destroy();
    g_musicPopup.destroy();
    g_controlCenter.destroy();
    g_dock.destroy();
    destroyBars();
    if (g_ctrlHwnd)
        DestroyWindow(g_ctrlHwnd);
    return 0;
}
