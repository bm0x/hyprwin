// hyprbar — the Hyprwin bar.
//
// A thin frontend: it owns no window-management state. Geometry and theme
// come from hyprwin.conf, live state (workspace, layout, tiling) comes from
// the IPC pipe, and every action it offers is a dispatch over that pipe.
// One bar window is created per monitor, each showing its own workspace.

#include <windows.h>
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

namespace {

constexpr wchar_t  kBarWindowClass[]  = L"HyprwinBarWindow"; // keep in sync with hyprwin/src/main.cpp
constexpr UINT_PTR kTimerId           = 1;
constexpr UINT     kTickMs            = 1000;
constexpr UINT     kMsgRecreate       = WM_APP + 1;
constexpr int      kWorkspaceCount    = 9;
constexpr ULONGLONG kQueryIntervalMs  = 700;

constexpr int CMD_SETTINGS = 1;
constexpr int CMD_TILING   = 2;
constexpr int CMD_LAYOUT   = 3;
constexpr int CMD_QUIT_BAR = 4;
constexpr int CMD_QUIT_ALL = 5;

COLORREF rgb(std::uint32_t color) {
    return RGB((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);
}

// Blends two theme colors; used for muted text and hairlines.
COLORREF mixColor(COLORREF a, COLORREF b, int bWeight) {
    const auto channel = [a, b, bWeight](int shift) -> int {
        const int value = (static_cast<int>((a >> shift) & 0xFF) * (100 - bWeight) + static_cast<int>((b >> shift) & 0xFF) * bWeight) / 100;
        return std::clamp(value, 0, 255);
    };
    return RGB(channel(0), channel(8), channel(16));
}

void roundedRect(HDC dc, const RECT& rect, COLORREF fillColor, COLORREF borderColor, int radius) {
    const HBRUSH  brush = CreateSolidBrush(fillColor);
    const HPEN    pen   = CreatePen(PS_SOLID, 1, borderColor);
    const HGDIOBJ oldBrush = SelectObject(dc, brush);
    const HGDIOBJ oldPen   = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

int scale(int value, int dpi) {
    return MulDiv(value, dpi, 96);
}

// Per-monitor live state, refreshed over IPC. Nothing here is authoritative:
// the core owns it and this process only mirrors it.
struct Bar {
    HWND                              hwnd       = nullptr;
    HMONITOR                          monitor    = nullptr;
    HFONT                             font       = nullptr;
    HFONT                             fontBold   = nullptr;
    int                               dpi        = 96;
    int                               workspace  = 1;
    std::string                       layout      = "dwindle";
    bool                              online      = false;
    ULONGLONG                         lastQuery   = 0;
    std::array<RECT, kWorkspaceCount> workspaceRects{};
    RECT                              layoutRect{};
};

std::vector<std::unique_ptr<Bar>> g_bars;
hw::Config                        g_config;
std::filesystem::file_time_type   g_configWriteTime{};
HINSTANCE                         g_instance = nullptr;

bool         g_tiling = true;
std::wstring g_title;
std::wstring g_clock;

void updateClock() {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t buffer[8]{};
    swprintf(buffer, std::size(buffer), L"%02d:%02d", time.wHour, time.wMinute);
    g_clock = buffer;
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

// Refreshes one bar's state from the core. The bar asks for the workspace and
// layout of its own monitor so a multi-monitor setup shows the right
// indicator, falling back to the global view if the core does not know the
// point (e.g. an older build).
void queryCore(Bar& bar) {
    const ULONGLONG now = GetTickCount64();
    if (now - bar.lastQuery < kQueryIntervalMs)
        return;
    bar.lastQuery = now;

    std::string response;
    RECT        rect{};
    if (GetWindowRect(bar.hwnd, &rect)) {
        const int x = (rect.left + rect.right) / 2;
        const int y = (rect.top + rect.bottom) / 2;
        response    = hw::ipc::send("getmonitor " + std::to_string(x) + " " + std::to_string(y));
    }
    if (response.empty())
        response = hw::ipc::send("getoption");

    bar.online = !response.empty();
    if (!bar.online) {
        // Core went away: drop stale values instead of showing old ones.
        bar.workspace = 1;
        bar.layout    = "-";
        return;
    }

    std::size_t start = 0;
    while (start < response.size()) {
        const auto        end  = response.find('\n', start);
        const std::string line = response.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start                  = end == std::string::npos ? response.size() : end + 1;

        const auto equals = line.find(" = ");
        if (equals == std::string::npos)
            continue;

        const std::string key = line.substr(0, equals);
        const std::string value = line.substr(equals + 3);

        if (key == "general:workspace") {
            if (const int workspace = std::atoi(value.c_str()); workspace >= 1 && workspace <= kWorkspaceCount)
                bar.workspace = workspace;
        } else if (key == "general:layout")
            bar.layout = value;
        else if (key == "general:tiling")
            g_tiling = value == "true";
    }
}

RECT barRectFor(const Bar& bar) {
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(bar.monitor, &info))
        return {};

    const RECT monitor = info.rcMonitor;
    const RECT work    = info.rcWork;
    const int  size    = scale(g_config.barSize, bar.dpi);

    if (g_config.barEdge == "bottom")
        return RECT{work.left, work.bottom - size, work.right, work.bottom};
    if (g_config.barEdge == "left")
        return RECT{work.left, monitor.top, work.left + size, monitor.bottom};
    if (g_config.barEdge == "right")
        return RECT{work.right - size, monitor.top, work.right, monitor.bottom};
    return RECT{work.left, work.top, work.right, work.top + size};
}

void positionBar(Bar& bar) {
    const RECT target = barRectFor(bar);

    RECT current{};
    if (GetWindowRect(bar.hwnd, &current) && current.left == target.left && current.top == target.top &&
        current.right == target.right && current.bottom == target.bottom)
        return;

    SetWindowPos(bar.hwnd, HWND_TOPMOST, target.left, target.top, target.right - target.left, target.bottom - target.top, SWP_NOACTIVATE);
}

void paint(Bar& bar) {
    PAINTSTRUCT paintStruct{};
    HDC         dc = BeginPaint(bar.hwnd, &paintStruct);

    RECT client{};
    GetClientRect(bar.hwnd, &client);
    const int width  = client.right;
    const int height = client.bottom;

    if (width > 0 && height > 0 && bar.font) {
        HDC     mem       = CreateCompatibleDC(dc);
        HBITMAP bitmap    = CreateCompatibleBitmap(dc, width, height);
        HGDIOBJ oldBitmap = SelectObject(mem, bitmap);
        HGDIOBJ oldFont   = SelectObject(mem, bar.font);

        const auto& theme = g_config.theme;

        HBRUSH background = CreateSolidBrush(rgb(theme.barBg));
        FillRect(mem, &client, background);
        DeleteObject(background);

        SetBkMode(mem, TRANSPARENT);

        const bool vertical = height > width;
        const int  pad      = scale(5, bar.dpi);
        const int  button   = scale(vertical ? 24 : 26, bar.dpi);
        const int  step     = button + scale(2, bar.dpi);

        int cursor = pad;
        for (int i = 0; i < kWorkspaceCount; ++i) {
            RECT rect = vertical ? RECT{pad, cursor, width - pad, cursor + button} : RECT{cursor, pad, cursor + button, height - pad};
            bar.workspaceRects[i] = rect;

            const bool active = bar.online && (i + 1 == bar.workspace);
            if (active) {
                RECT pill = rect;
                InflateRect(&pill, -scale(1, bar.dpi), -scale(3, bar.dpi));
                roundedRect(mem, pill, rgb(theme.barActive), rgb(theme.barActive), scale(7, bar.dpi));
            }

            const COLORREF label = active ? rgb(theme.barBg) : bar.online ? rgb(theme.barFg) : mixColor(rgb(theme.barBg), rgb(theme.barFg), 40);
            SetTextColor(mem, label);
            const wchar_t labelText[2] = {static_cast<wchar_t>(L'0' + i + 1), L'\0'};
            DrawTextW(mem, labelText, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

            cursor += step;
        }

        if (!vertical) {
            // Hairline between the workspaces and the layout, then the layout
            // name, the focused title and a bold clock.
            const int  separatorX = cursor + pad;
            const RECT separator{separatorX, scale(8, bar.dpi), separatorX + 1, height - scale(8, bar.dpi)};
            HBRUSH     separatorBrush = CreateSolidBrush(mixColor(rgb(theme.barBg), rgb(theme.barFg), 22));
            FillRect(mem, &separator, separatorBrush);
            DeleteObject(separatorBrush);

            SetTextColor(mem, mixColor(rgb(theme.barBg), rgb(theme.barFg), 70));
            RECT layout{separatorX + scale(8, bar.dpi), pad, separatorX + scale(8, bar.dpi) + scale(72, bar.dpi), height - pad};
            bar.layoutRect = layout;
            const std::string layoutText = bar.online ? bar.layout : "offline";
            DrawTextA(mem, layoutText.c_str(), -1, &layout, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            if (!g_title.empty()) {
                RECT title{layout.right + pad, pad, width - scale(64, bar.dpi) - pad, height - pad};
                if (title.right > title.left) {
                    SetTextColor(mem, rgb(theme.barFg));
                    DrawTextW(mem, g_title.c_str(), -1, &title, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                }
            }

            HGDIOBJ oldFont = SelectObject(mem, bar.fontBold ? bar.fontBold : bar.font);
            RECT    clock{width - scale(56, bar.dpi), pad, width - pad, height - pad};
            SetTextColor(mem, rgb(theme.accent));
            DrawTextW(mem, g_clock.c_str(), -1, &clock, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            SelectObject(mem, oldFont);
        } else {
            // A vertical bar has no room for a clock or the window title.
            SetTextColor(mem, mixColor(rgb(theme.barBg), rgb(theme.barFg), 70));
            RECT layout{pad, cursor + pad, width - pad, cursor + pad + scale(20, bar.dpi)};
            bar.layoutRect = layout;
            const std::string layoutText = bar.online && !bar.layout.empty() ? bar.layout.substr(0, 1) : "-";
            DrawTextA(mem, layoutText.c_str(), -1, &layout, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        BitBlt(dc, 0, 0, width, height, mem, 0, 0, SRCCOPY);

        SelectObject(mem, oldBitmap);
        SelectObject(mem, oldFont);
        DeleteObject(bitmap);
        DeleteObject(mem);
    }

    EndPaint(bar.hwnd, &paintStruct);
}

void refreshAll() {
    updateTitle();
    for (const auto& bar : g_bars) {
        queryCore(*bar);
        InvalidateRect(bar->hwnd, nullptr, FALSE);
    }
}

void onClick(const Bar& bar, int x, int y) {
    const POINT point{x, y};

    for (int i = 0; i < kWorkspaceCount; ++i) {
        if (PtInRect(&bar.workspaceRects[i], point)) {
            POINT screen = point;
            ClientToScreen(bar.hwnd, &screen);
            hw::ipc::send("dispatch workspaceat " + std::to_string(i + 1) + " " + std::to_string(screen.x) + " " + std::to_string(screen.y));
            refreshAll();
            return;
        }
    }

    if (PtInRect(&bar.layoutRect, point)) {
        hw::ipc::send("dispatch layout next");
        refreshAll();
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
    AppendMenuW(menu, MF_STRING, CMD_LAYOUT, L"Layout: next");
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
    bar->font = CreateFontW(-scale(11, bar->dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                            CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    bar->fontBold = CreateFontW(-scale(11, bar->dpi), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    SetTimer(bar->hwnd, kTimerId, kTickMs, nullptr);

    positionBar(*bar); // re-run now that the real DPI is known
    queryCore(*bar);

    // WS_POPUP without WS_VISIBLE stays hidden: positionBar() only moves the
    // window (SWP_NOACTIVATE, no SWP_SHOWWINDOW), so show it explicitly here.
    ShowWindow(bar->hwnd, SW_SHOWNA);

    g_bars.push_back(std::move(bar));
}

void destroyBars() {
    for (const auto& bar : g_bars) {
        KillTimer(bar->hwnd, kTimerId);
        DestroyWindow(bar->hwnd);
        if (bar->font)
            DeleteObject(bar->font);
        if (bar->fontBold)
            DeleteObject(bar->fontBold);
    }
    g_bars.clear();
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
}

void onTick() {
    reloadConfigIfChanged();
    updateClock();
    updateTitle();

    for (const auto& bar : g_bars) {
        queryCore(*bar);
        positionBar(*bar);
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
        case WM_LBUTTONUP:
            if (bar)
                onClick(*bar, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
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
            break;
        case WM_DISPLAYCHANGE:
            // Monitor layout changed: rebuild the set of bars. Deferred so we
            // never destroy windows from inside their own message handler.
            PostMessageW(hwnd, kMsgRecreate, 0, 0);
            return 0;
        case kMsgRecreate:
            recreateBars();
            return 0;
        case WM_DESTROY: return 0;
        default: break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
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

    recreateBars();

    // Real-time refresh: the core signals every state change through the
    // shared API. The 1 s timer stays for the clock and as a fallback.
    hyprwin_client_connect();
    HANDLE      apiEvent = static_cast<HANDLE>(hyprwin_client_event());
    const DWORD apiEventCount = apiEvent ? 1 : 0;

    MSG message{};
    for (;;) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(apiEventCount, &apiEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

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
    destroyBars();
    return 0;
}
