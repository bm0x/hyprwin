// hyprwin-settings — standalone options window using the shared SettingsPanel
// (identical to the SETTINGS tab inside hyprshell.exe).

#include <windows.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <string>

#include "ui/Gui.hpp"
#include "ui/SettingsPanel.hpp"

namespace {

using hw::ui::Rect;
namespace sp = hw::ui::sp;

constexpr wchar_t kWindowClass[] = L"HyprwinSettingsWindow";
constexpr UINT    kRefreshTimer  = 1;
constexpr UINT    kFrameTimer    = 2;

HWND                  g_window = nullptr;
hw::ui::Gui           g_gui;
hw::ui::SettingsPanel g_panel;
bool                  g_frameTimer = false;

void paint() {
    auto& g = g_gui;
    g.tk    = hw::ui::tokensFromTheme(g_panel.config.theme);
    if (!g.begin())
        return;

    using namespace hw::ui;
    const float W = g.width(), H = g.height(), pad = sp::xl;

    // Header
    g.text({pad, 14, 300, 34}, L"Hyprwin", g.tk.fgPrimary, type::title, true);
    g.text({pad + 98, 14, 200, 34}, L"Settings", g.tk.fgSecondary, type::title);
    const std::wstring pill = g_panel.s.online ? L"core online \u00b7 workspace " + std::to_wstring(g_panel.s.workspace) : L"core offline";
    Rect pr{W - pad - 230, 18, 230, 26};
    g.fill(pr, withAlpha(g_panel.s.online ? g.tk.ok : g.tk.error, 0.14f), 13);
    g.circle(pr.x + 14, pr.y + 13, 4, g_panel.s.online ? g.tk.ok : g.tk.error);
    g.text({pr.x + 26, pr.y, pr.w - 30, pr.h}, pill, g.tk.fgPrimary, type::caption);

    // Shared 4-card settings grid
    g_panel.draw(g, g_window, {pad, 62, W - 2 * pad, H - 114}, 100);

    // Footer
    const float fy = H - 40;
    if (g.button(200, {pad, fy, 140, 30}, L"Open config", false))
        g_panel.openConfigFile();
    if (g.button(202, {pad + 148, fy, 100, 30}, L"Refresh", true))
        g_panel.load(true);
    g.text({pad + 264, fy, W - pad * 2 - 264, 30}, g_panel.status, g.tk.fgSecondary, type::caption);

    const bool again = g.end();
    if (again && !g_frameTimer) {
        SetTimer(g_window, kFrameTimer, 16, nullptr);
        g_frameTimer = true;
    } else if (!again && g_frameTimer) {
        KillTimer(g_window, kFrameTimer);
        g_frameTimer = false;
    }
}

void mouse(LPARAM lp) {
    const float s = g_gui.scale();
    g_gui.mx      = GET_X_LPARAM(lp) / s;
    g_gui.my      = GET_Y_LPARAM(lp) / s;
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            g_window = hwnd;
            g_gui.init(hwnd);
            {
                BOOL anim = TRUE;
                SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anim, 0);
                g_gui.reduceMotion = !anim;
            }
            g_panel.load(true);
            SetTimer(hwnd, kRefreshTimer, 1000, nullptr);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_SIZE: g_gui.resize(); InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_DPICHANGED: {
            const RECT* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_MOUSEMOVE: mouse(lp); InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_MOUSELEAVE: g_gui.mx = g_gui.my = -1; InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_LBUTTONDOWN: SetCapture(hwnd); mouse(lp); g_gui.down = g_gui.downEdge = true; InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_LBUTTONUP: ReleaseCapture(); mouse(lp); g_gui.down = false; InvalidateRect(hwnd, nullptr, FALSE); return 0;
        case WM_KEYDOWN:
            if (wp == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_TIMER:
            if (wp == kFrameTimer)
                InvalidateRect(hwnd, nullptr, FALSE);
            else if (wp == kRefreshTimer && !g_gui.down) {
                g_panel.refreshFromCore();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.lpfnWndProc   = windowProc;
    wc.hInstance     = instance;
    wc.lpszClassName = kWindowClass;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&wc))
        return 1;

    const UINT  dpi   = GetDpiForSystem();
    const int   w     = MulDiv(760, dpi, 96);
    const int   h     = MulDiv(620, dpi, 96);
    RECT        rc{0, 0, w, h};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, dpi);
    HWND window = CreateWindowExW(0, kWindowClass, L"Hyprwin Settings", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                  rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, instance, nullptr);
    if (!window)
        return 1;
    BOOL dark = TRUE;
    DwmSetWindowAttribute(window, 20, &dark, sizeof(dark));
    ShowWindow(window, SW_SHOW);

    MSG m{};
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
