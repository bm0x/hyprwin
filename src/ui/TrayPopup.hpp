// Background Apps / System Tray popup toggled from hyprbar.
//
// Lists running background GUI/tray apps (Discord, Steam, Spotify, OBS,
// OneDrive, YouTube Music, etc.) with their real native exe icons. Clicking an
// app re-activates/opens it; middle-click closes it. Also offers a 1-click
// button to toggle the native Windows taskbar if a legacy tray menu is needed.
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class TrayPopup {
public:
    struct BgApp {
        std::wstring name;
        std::wstring exePath;
        HWND         hwnd  = nullptr;
        HICON        hicon = nullptr;
    };

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinTrayPopupWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Background Apps", WS_POPUP,
                                0, 0, 290, 260, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 240, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        clearItems();
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setConfig(const hw::Config& cfg) {
        config_ = cfg;
        gui_.tk = tokensFromTheme(config_.theme);
        if (hwnd_) {
            const COLORREF border = RGB((config_.theme.accent >> 16) & 0xFF, (config_.theme.accent >> 8) & 0xFF, config_.theme.accent & 0xFF);
            DwmSetWindowAttribute(hwnd_, 34, &border, sizeof(border));
            if (IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    bool isVisible() const { return hwnd_ && IsWindowVisible(hwnd_); }

    void toggle(HMONITOR monitor) {
        if (!hwnd_)
            return;
        if (IsWindowVisible(hwnd_)) {
            hide();
            return;
        }
        show(monitor);
    }

    void show(HMONITOR monitor) {
        if (!hwnd_)
            return;
        scanBackgroundApps();

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(monitor, &mi))
            return;

        const UINT dpi  = GetDpiForWindow(hwnd_);
        const int  rows = std::clamp(static_cast<int>(items_.size()), 1, 7);
        const int  w    = MulDiv(296, dpi, 96);
        const int  h    = MulDiv(78 + rows * 34, dpi, 96);
        const int  padX = MulDiv(12, dpi, 96);
        const int  barH = MulDiv(config_.barSize + 12, dpi, 96);

        const int x = mi.rcMonitor.right - w - padX;
        const int y = (config_.barEdge == "bottom") ? (mi.rcMonitor.bottom - h - barH) : (mi.rcMonitor.top + barH);

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
        gui_.resize();
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void hide() {
        if (hwnd_)
            ShowWindow(hwnd_, SW_HIDE);
    }

private:
    void clearItems() {
        for (auto& [k, b] : bitmaps_) {
            if (b)
                b->Release();
        }
        bitmaps_.clear();
        for (auto& it : items_) {
            if (it.hicon)
                DestroyIcon(it.hicon);
        }
        items_.clear();
    }

    static bool isSystemNoise(const std::wstring& lowerExe) {
        static const wchar_t* const kSkip[] = {
            L"explorer", L"hyprwin", L"hyprbar", L"hyprshell", L"hyprwin-settings", L"textinputhost",
            L"applicationframehost", L"shellexperiencehost", L"startmenuexperiencehost", L"searchhost",
            L"lockapp", L"runtimebroker", L"sihost", L"ctfmon", L"dwm", L"conhost", L"svchost",
            L"widgets", L"widgetservice", L"systemsettings", L"securityhealthsystray",
        };
        for (const wchar_t* s : kSkip) {
            if (lowerExe == s)
                return true;
        }
        return false;
    }

    void scanBackgroundApps() {
        clearItems();

        // Map process IDs to any top-level window they own (for restore/close).
        std::map<DWORD, HWND> pidHwnd;
        EnumWindows(
            [](HWND h, LPARAM lp) -> BOOL {
                auto* m = reinterpret_cast<std::map<DWORD, HWND>*>(lp);
                if (GetWindow(h, GW_OWNER) == nullptr) {
                    DWORD pid = 0;
                    GetWindowThreadProcessId(h, &pid);
                    if (pid && !m->contains(pid))
                        (*m)[pid] = h;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&pidHwnd));

        // Walk running user processes so tray-only apps with message-only or
        // titleless windows (Tailscale, Steam, EpicGamesLauncher, Discord, etc.)
        // are always discovered.
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return;

        std::set<std::wstring> seen;
        PROCESSENTRY32W        pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                if (!proc)
                    continue;
                wchar_t      pathBuf[MAX_PATH]{};
                DWORD        sz = MAX_PATH;
                std::wstring fullPath;
                if (QueryFullProcessImageNameW(proc, 0, pathBuf, &sz))
                    fullPath = pathBuf;
                CloseHandle(proc);
                if (fullPath.empty())
                    continue;

                std::wstring lowerPath = fullPath;
                for (auto& ch : lowerPath)
                    ch = static_cast<wchar_t>(towlower(ch));
                // Only user-installed apps (Program Files, LocalAppData, etc.), never Windows system hosts
                if (lowerPath.find(L"\\windows\\") != std::wstring::npos)
                    continue;

                std::wstring stem = std::filesystem::path(fullPath).stem().wstring();
                std::wstring low  = stem;
                for (auto& ch : low)
                    ch = static_cast<wchar_t>(towlower(ch));

                // Skip helper/webengine/crashpad/updater background child processes
                if (isSystemNoise(low) || low.find(L"helper") != std::wstring::npos || low.find(L"crash") != std::wstring::npos ||
                    low.find(L"update") != std::wstring::npos || low.find(L"service") != std::wstring::npos ||
                    low.find(L"webhelper") != std::wstring::npos || low.find(L"daemon") != std::wstring::npos ||
                    low == L"tailscaled" || low == L"conhost" || low == L"cmd" || low == L"powershell")
                    continue;

                // Include only processes that have a window handle (GUI/tray apps) OR known tray clients
                const bool knownTray = (low.find(L"tailscale") != std::wstring::npos || low == L"steam" ||
                                        low.find(L"epicgames") != std::wstring::npos || low == L"discord" ||
                                        low == L"spotify" || low == L"obs64" || low == L"onedrive" ||
                                        low.find(L"youtube") != std::wstring::npos || low.find(L"torrent") != std::wstring::npos);
                auto       itHwnd    = pidHwnd.find(pe.th32ProcessID);
                if (!knownTray && itHwnd == pidHwnd.end())
                    continue;
                // Skip apps already visibly open on screen (those are in the Dock & workspace pills)
                if (itHwnd != pidHwnd.end() && IsWindowVisible(itHwnd->second) && !IsIconic(itHwnd->second) &&
                    GetWindowTextLengthW(itHwnd->second) > 0 && !knownTray)
                    continue;

                if (!seen.insert(low).second)
                    continue;

                BgApp app;
                app.name    = stem;
                app.exePath = fullPath;
                app.hwnd    = (itHwnd != pidHwnd.end()) ? itHwnd->second : nullptr;
                SHFILEINFOW sfi{};
                if (SHGetFileInfoW(fullPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON))
                    app.hicon = sfi.hIcon;
                items_.push_back(std::move(app));
            } while (Process32NextW(snap, &pe) && items_.size() < 18);
        }
        CloseHandle(snap);

        std::sort(items_.begin(), items_.end(),
                  [](const BgApp& a, const BgApp& b) { return lstrcmpiW(a.name.c_str(), b.name.c_str()) < 0; });
    }

    ID2D1Bitmap* bitmapFor(HICON hicon) {
        if (!hicon || !gui_.rt())
            return nullptr;
        if (bitmapGen_ != gui_.targetGen()) {
            for (auto& [k, b] : bitmaps_) {
                if (b)
                    b->Release();
            }
            bitmaps_.clear();
            bitmapGen_ = gui_.targetGen();
        }
        if (auto it = bitmaps_.find(hicon); it != bitmaps_.end())
            return it->second;

        constexpr int kSz = 20;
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
            gui_.rt()->CreateBitmap(D2D1::SizeU(kSz, kSz), bits, kSz * 4, props, &bmp);
        }

        SelectObject(memDC, old);
        DeleteObject(dib);
        DeleteDC(memDC);
        ReleaseDC(nullptr, screen);

        if (bmp)
            bitmaps_[hicon] = bmp;
        return bmp;
    }

    void paint() {
        auto& g = gui_;
        g.tk    = tokensFromTheme(config_.theme);
        if (!g.begin())
            return;

        const float W = g.width(), H = g.height();
        g.fill({0, 0, W, H}, g.tk.bgElevated, radius::lg);
        g.stroke({0, 0, W, H}, withAlpha(g.tk.accent, 0.45f), radius::lg, 1.2f);

        g.text({14.f, 10.f, W - 28.f, 22.f}, L"Apps en segundo plano", g.tk.accent, type::body, true, 0);

        itemRects_.clear();
        float y = 36.f;
        if (items_.empty()) {
            g.text({14.f, y + 4.f, W - 28.f, 24.f}, L"Sin apps ocultas en segundo plano", g.tk.fgSecondary, type::caption, false, 0);
        } else {
            const int vis = std::min<int>(static_cast<int>(items_.size()), 7);
            for (int i = 0; i < vis; ++i) {
                const Rect r{12.f, y, W - 24.f, 30.f};
                itemRects_.push_back(r);
                const bool hot = g.hit(r);
                g.fill(r, hot ? withAlpha(g.tk.accent, 0.20f) : g.tk.bgSurface, radius::sm);
                if (hot)
                    g.stroke(r, withAlpha(g.tk.accent, 0.6f), radius::sm);

                if (ID2D1Bitmap* bmp = bitmapFor(items_[i].hicon)) {
                    const D2D1_RECT_F dest{r.x + 8.f, r.y + 6.f, r.x + 26.f, r.y + 24.f};
                    g.rt()->DrawBitmap(bmp, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    g.icon({r.x + 6.f, r.y + 4.f, 22.f, 22.f}, fluent::kApps, g.tk.accent, 14.f);
                }
                g.text({r.x + 34.f, r.y, r.w - 42.f, r.h}, items_[i].name, g.tk.fgPrimary, type::caption + 0.5f, false, 0);
                y += 34.f;
            }
        }

        // Bottom button: summon native Windows 11 Tray Overflow flyout (real right-click menus!)
        trayToggleRect_ = {12.f, H - 34.f, W - 24.f, 24.f};
        const bool thot = g.hit(trayToggleRect_);
        g.fill(trayToggleRect_, thot ? withAlpha(g.tk.accent, 0.24f) : g.tk.bgSurface, radius::sm);
        g.stroke(trayToggleRect_, withAlpha(g.tk.accent, thot ? 0.8f : 0.3f), radius::sm);
        g.text(trayToggleRect_, L"Abrir bandeja nativa (men\u00fas clic derecho)", thot ? g.tk.fgPrimary : g.tk.accent,
               type::caption - 0.5f, true, 1);

        g.end();
    }

    static void summonNativeTrayOverflow() {
        // Temporarily ensure Shell_TrayWnd is visible so Win+B -> Space opens
        // Windows 11's native System Tray Overflow flyout with full right-click menus.
        if (const HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr)) {
            if (!IsWindowVisible(tb))
                ShowWindow(tb, SW_SHOWNA);
        }
        INPUT winB[4]{};
        winB[0].type = INPUT_KEYBOARD; winB[0].ki.wVk = VK_LWIN;
        winB[1].type = INPUT_KEYBOARD; winB[1].ki.wVk = 'B';
        winB[2].type = INPUT_KEYBOARD; winB[2].ki.wVk = 'B';    winB[2].ki.dwFlags = KEYEVENTF_KEYUP;
        winB[3].type = INPUT_KEYBOARD; winB[3].ki.wVk = VK_LWIN; winB[3].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(4, winB, sizeof(INPUT));
        Sleep(80);
        INPUT sp[2]{};
        sp[0].type = INPUT_KEYBOARD; sp[0].ki.wVk = VK_SPACE;
        sp[1].type = INPUT_KEYBOARD; sp[1].ki.wVk = VK_SPACE; sp[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, sp, sizeof(INPUT));
    }

    void onLeftClick(float fx, float fy) {
        if (trayToggleRect_.contains(fx, fy)) {
            hide();
            summonNativeTrayOverflow();
            return;
        }
        for (std::size_t i = 0; i < itemRects_.size() && i < items_.size(); ++i) {
            if (itemRects_[i].contains(fx, fy)) {
                const BgApp app = items_[i];
                hide();
                // Single-instance tray apps (Discord, Steam, Spotify, OBS) re-open cleanly via ShellExecuteW,
                // falling back to restoring their hidden HWND.
                if (IsWindow(app.hwnd) && IsIconic(app.hwnd)) {
                    ShowWindow(app.hwnd, SW_RESTORE);
                    SetForegroundWindow(app.hwnd);
                } else if (!app.exePath.empty()) {
                    ShellExecuteW(nullptr, L"open", app.exePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                } else if (IsWindow(app.hwnd)) {
                    ShowWindow(app.hwnd, SW_SHOW);
                    SetForegroundWindow(app.hwnd);
                }
                return;
            }
        }
    }

    void onMiddleClick(float fx, float fy) {
        for (std::size_t i = 0; i < itemRects_.size() && i < items_.size(); ++i) {
            if (itemRects_[i].contains(fx, fy)) {
                if (IsWindow(items_[i].hwnd))
                    PostMessageW(items_[i].hwnd, WM_CLOSE, 0, 0);
                scanBackgroundApps();
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<TrayPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<TrayPopup*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
        if (!self)
            return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                BeginPaint(hwnd, &ps);
                self->paint();
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_SIZE: self->gui_.resize(); return 0;
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE)
                    self->hide();
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE)
                    self->hide();
                return 0;
            case WM_MOUSEMOVE: {
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONUP: {
                const float s = self->gui_.scale();
                self->onLeftClick(GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s);
                return 0;
            }
            case WM_MBUTTONUP: {
                const float s = self->gui_.scale();
                self->onMiddleClick(GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s);
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND                          hwnd_ = nullptr;
    hw::Config                    config_;
    Gui                           gui_;
    std::vector<BgApp>            items_;
    std::vector<Rect>             itemRects_;
    Rect                          trayToggleRect_{};
    std::map<HICON, ID2D1Bitmap*> bitmaps_;
    std::uint32_t                 bitmapGen_ = 0;
};

} // namespace hw::ui
