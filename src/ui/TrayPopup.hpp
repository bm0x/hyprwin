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

        const UINT dpi      = GetDpiForWindow(hwnd_);
        scrollRow_          = 0;
        const int totalRows = items_.empty() ? 1 : static_cast<int>((items_.size() + kCols - 1) / kCols);
        const int visRows   = std::clamp(totalRows, 1, kMaxVisRows);
        const int w         = MulDiv(384, dpi, 96);
        const int h         = MulDiv(54 + visRows * 74, dpi, 96);
        const int padX      = MulDiv(12, dpi, 96);
        const int barH      = MulDiv(config_.barSize + 12, dpi, 96);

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
                if (SHGetFileInfoW(fullPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON))
                    app.hicon = sfi.hIcon;
                items_.push_back(std::move(app));
            } while (Process32NextW(snap, &pe) && items_.size() < 60);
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

        constexpr int kSz = 36;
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
            auto* px = static_cast<std::uint8_t*>(bits);
            for (int i = 0; i < kSz * kSz; ++i) {
                const std::uint8_t a = px[i * 4 + 3];
                px[i * 4 + 0]        = static_cast<std::uint8_t>((px[i * 4 + 0] * a) / 255);
                px[i * 4 + 1]        = static_cast<std::uint8_t>((px[i * 4 + 1] * a) / 255);
                px[i * 4 + 2]        = static_cast<std::uint8_t>((px[i * 4 + 2] * a) / 255);
            }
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

        const std::wstring header = L"Apps en segundo plano (" + std::to_wstring(items_.size()) + L")";
        g.text({14.f, 10.f, W - 28.f, 22.f}, header, g.tk.accent, type::body, true, 0);

        tileRects_.clear();
        const float gridTop  = 38.f;
        const float gridLeft = 12.f;
        const float gridW    = W - 30.f;
        const float cellW    = gridW / static_cast<float>(kCols);
        const float cellH    = 74.f;
        const int   totRows  = items_.empty() ? 0 : static_cast<int>((items_.size() + kCols - 1) / kCols);
        const int   visRows  = std::clamp(totRows, 1, kMaxVisRows);

        if (items_.empty()) {
            g.text({14.f, gridTop + 14.f, W - 28.f, 24.f}, L"Sin apps ocultas en segundo plano", g.tk.fgSecondary, type::caption, false, 1);
        } else {
            const int startIdx = scrollRow_ * kCols;
            const int endIdx   = std::min<int>(static_cast<int>(items_.size()), startIdx + kCols * visRows);
            for (int idx = startIdx; idx < endIdx; ++idx) {
                const int  rel = idx - startIdx;
                const int  row = rel / kCols;
                const int  col = rel % kCols;
                const Rect r{gridLeft + col * cellW + 3.f, gridTop + row * cellH + 3.f, cellW - 6.f, cellH - 6.f};
                tileRects_.push_back({r, idx});
                const bool hot = g.hit(r);
                g.fill(r, hot ? withAlpha(g.tk.accent, 0.22f) : g.tk.bgSurface, radius::md);
                if (hot)
                    g.stroke(r, withAlpha(g.tk.accent, 0.65f), radius::md);

                const float iconSz = 32.f;
                const float ix     = r.x + (r.w - iconSz) * 0.5f;
                const float iy     = r.y + 8.f;
                if (ID2D1Bitmap* bmp = bitmapFor(items_[static_cast<std::size_t>(idx)].hicon)) {
                    g.rt()->DrawBitmap(bmp, D2D1::RectF(ix, iy, ix + iconSz, iy + iconSz), 1.f,
                                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    g.icon({ix, iy, iconSz, iconSz}, fluent::kApps, g.tk.accent, 18.f);
                }

                const Rect labelR{r.x + 4.f, iy + iconSz + 4.f, r.w - 8.f, r.h - (iconSz + 14.f)};
                g.pushClip(labelR);
                g.text(labelR, items_[static_cast<std::size_t>(idx)].name, hot ? g.tk.fgPrimary : g.tk.fgSecondary, type::caption - 0.5f,
                       false, 1);
                g.popClip();
            }

            // Subtle vertical scrollbar when more rows exist
            if (totRows > kMaxVisRows) {
                const float trackX = W - 10.f;
                const float trackH = static_cast<float>(visRows) * cellH - 8.f;
                const float thumbH = std::max(24.f, trackH * (static_cast<float>(kMaxVisRows) / static_cast<float>(totRows)));
                const float frac   = static_cast<float>(scrollRow_) / static_cast<float>(totRows - kMaxVisRows);
                const float thumbY = gridTop + 4.f + frac * (trackH - thumbH);
                g.fill({trackX, gridTop + 4.f, 4.f, trackH}, withAlpha(g.tk.fgSecondary, 0.14f), 2.f);
                g.fill({trackX, thumbY, 4.f, thumbH}, withAlpha(g.tk.accent, 0.65f), 2.f);
            }
        }

        g.text({14.f, H - 18.f, W - 28.f, 14.f}, L"Clic abrir  \u00b7  Clic derecho opciones  \u00b7  Rueda desplazar", g.tk.fgSecondary,
               type::caption - 1.5f, false, 1);

        g.end();
    }

    static void terminateByExePath(const std::wstring& targetPath) {
        if (targetPath.empty())
            return;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE)
            return;
        PROCESSENTRY32W pe{sizeof(pe)};
        if (Process32FirstW(snap, &pe)) {
            do {
                HANDLE q = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (!q)
                    continue;
                wchar_t buf[MAX_PATH]{};
                DWORD   sz = MAX_PATH;
                if (QueryFullProcessImageNameW(q, 0, buf, &sz) && lstrcmpiW(buf, targetPath.c_str()) == 0)
                    TerminateProcess(q, 0);
                CloseHandle(q);
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }

    void onLeftClick(float fx, float fy) {
        for (const auto& [r, idx] : tileRects_) {
            if (r.contains(fx, fy) && idx >= 0 && static_cast<std::size_t>(idx) < items_.size()) {
                const BgApp app = items_[static_cast<std::size_t>(idx)];
                hide();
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

    void onRightClick(float fx, float fy) {
        int hitIdx = -1;
        for (const auto& [r, idx] : tileRects_) {
            if (r.contains(fx, fy) && idx >= 0 && static_cast<std::size_t>(idx) < items_.size()) {
                hitIdx = idx;
                break;
            }
        }
        if (hitIdx < 0)
            return;

        const BgApp app = items_[static_cast<std::size_t>(hitIdx)];
        HMENU       menu = CreatePopupMenu();
        if (!menu)
            return;

        AppendMenuW(menu, MF_STRING, 1, L"Abrir / Traer al frente");
        if (!app.exePath.empty()) {
            AppendMenuW(menu, MF_STRING, 2, L"Ejecutar como administrador");
            AppendMenuW(menu, MF_STRING, 3, L"Abrir ubicaci\u00f3n del archivo");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        if (IsWindow(app.hwnd))
            AppendMenuW(menu, MF_STRING, 4, L"Cerrar ventana");
        if (!app.exePath.empty())
            AppendMenuW(menu, MF_STRING, 5, L"Finalizar proceso");

        POINT pt{};
        GetCursorPos(&pt);
        inMenu_ = true;
        SetForegroundWindow(hwnd_);
        const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);
        inMenu_ = false;

        if (cmd == 1) {
            hide();
            if (IsWindow(app.hwnd) && IsIconic(app.hwnd)) {
                ShowWindow(app.hwnd, SW_RESTORE);
                SetForegroundWindow(app.hwnd);
            } else if (!app.exePath.empty()) {
                ShellExecuteW(nullptr, L"open", app.exePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (IsWindow(app.hwnd)) {
                ShowWindow(app.hwnd, SW_SHOW);
                SetForegroundWindow(app.hwnd);
            }
        } else if (cmd == 2 && !app.exePath.empty()) {
            hide();
            ShellExecuteW(nullptr, L"runas", app.exePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == 3 && !app.exePath.empty()) {
            hide();
            const std::wstring arg = L"/select,\"" + app.exePath + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        } else if (cmd == 4 && IsWindow(app.hwnd)) {
            PostMessageW(app.hwnd, WM_CLOSE, 0, 0);
            Sleep(100);
            scanBackgroundApps();
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else if (cmd == 5 && !app.exePath.empty()) {
            terminateByExePath(app.exePath);
            Sleep(120);
            scanBackgroundApps();
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void onMiddleClick(float fx, float fy) {
        for (const auto& [r, idx] : tileRects_) {
            if (r.contains(fx, fy) && idx >= 0 && static_cast<std::size_t>(idx) < items_.size()) {
                if (IsWindow(items_[static_cast<std::size_t>(idx)].hwnd))
                    PostMessageW(items_[static_cast<std::size_t>(idx)].hwnd, WM_CLOSE, 0, 0);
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
                if (LOWORD(wp) == WA_INACTIVE && !self->inMenu_)
                    self->hide();
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE)
                    self->hide();
                return 0;
            case WM_MOUSEWHEEL: {
                const int totRows   = self->items_.empty() ? 0 : static_cast<int>((self->items_.size() + kCols - 1) / kCols);
                const int maxScroll = std::max(0, totRows - kMaxVisRows);
                const int delta     = GET_WHEEL_DELTA_WPARAM(wp);
                self->scrollRow_    = std::clamp(self->scrollRow_ - (delta > 0 ? 1 : -1), 0, maxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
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
            case WM_RBUTTONUP: {
                const float s = self->gui_.scale();
                self->onRightClick(GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s);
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

    static constexpr int                kCols       = 4;
    static constexpr int                kMaxVisRows = 3;
    HWND                                hwnd_       = nullptr;
    hw::Config                          config_;
    Gui                                 gui_;
    int                                 scrollRow_  = 0;
    bool                                inMenu_     = false;
    std::vector<BgApp>                  items_;
    std::vector<std::pair<Rect, int>>   tileRects_;
    std::map<HICON, ID2D1Bitmap*>       bitmaps_;
    std::uint32_t                       bitmapGen_  = 0;
};

} // namespace hw::ui
