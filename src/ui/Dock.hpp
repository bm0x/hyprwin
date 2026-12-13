// macOS-style floating expandable Dock for Hyprwin.
//
// Professional, stable behavior:
// - Icons keep a strict, stable insertion order (never reshuffled by Z-order).
// - Clicking an icon:
//     * minimized        -> restores and brings to front
//     * not focused      -> brings to front (with AttachThreadInput fallback)
//     * already focused  -> minimizes cleanly via native WM_SYSCOMMAND SC_MINIMIZE
// - Middle-click on an icon closes that app cleanly (WM_CLOSE).
// - Smooth slide + fade animation on show/hide (respects reduceMotion).
// - Hover magnification + floating title label for the hovered icon.
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class Dock {
public:
    struct AppItem {
        HWND         hwnd      = nullptr;
        std::wstring title;
        bool         minimized = false;
        bool         focused   = false;
        HICON        hicon     = nullptr;
    };

    std::function<void()> onOpenApps;
    std::function<void()> onOpenSettings;

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinDockWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Hyprwin Dock",
                                WS_POPUP, 0, 0, 320, 68, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        SetTimer(hwnd_, kPollTimer, 150, nullptr);
        return true;
    }

    void destroy() {
        clearBitmaps();
        if (hwnd_) {
            KillTimer(hwnd_, kPollTimer);
            KillTimer(hwnd_, kFrameTimer);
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

    void setReduceMotion(bool r) { gui_.reduceMotion = r; }

    void onDisplayChange() {
        clearBitmaps();
        gui_.resetTarget();
        if (hwnd_ && IsWindowVisible(hwnd_))
            pollVisibility();
    }

private:
    static constexpr UINT_PTR kPollTimer  = 1;
    static constexpr UINT_PTR kFrameTimer = 2;

    static HICON fetchWindowIcon(HWND h) {
        HICON icon = nullptr;
        SendMessageTimeoutW(h, WM_GETICON, ICON_BIG, 0, SMTO_ABORTIFHUNG, 40, reinterpret_cast<PDWORD_PTR>(&icon));
        if (!icon)
            icon = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICON));
        if (!icon)
            SendMessageTimeoutW(h, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG, 40, reinterpret_cast<PDWORD_PTR>(&icon));
        if (!icon)
            icon = reinterpret_cast<HICON>(GetClassLongPtrW(h, GCLP_HICONSM));
        return icon;
    }

    static bool isFullscreenForeground() {
        const HWND fg = GetForegroundWindow();
        if (!fg || !IsWindowVisible(fg) || IsIconic(fg))
            return false;
        wchar_t cls[64]{};
        GetClassNameW(fg, cls, 64);
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"HyprwinBarWindow") == 0 ||
            wcscmp(cls, L"HyprwinDockWindow") == 0 || wcscmp(cls, L"HyprwinShellWindow") == 0)
            return false;
        RECT        wr{};
        MONITORINFO mi{sizeof(mi)};
        if (!GetWindowRect(fg, &wr) || !GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi))
            return false;
        const RECT& m = mi.rcMonitor;
        return wr.left <= m.left + 2 && wr.top <= m.top + 2 && wr.right >= m.right - 2 && wr.bottom >= m.bottom - 2;
    }

    static void focusWindowReliably(HWND target) {
        if (!IsWindow(target))
            return;
        if (IsIconic(target))
            ShowWindow(target, SW_RESTORE);

        const HWND  curFg   = GetForegroundWindow();
        const DWORD curTid  = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
        const DWORD dstTid  = GetWindowThreadProcessId(target, nullptr);
        const DWORD selfTid = GetCurrentThreadId();

        bool attachedCur = false;
        bool attachedDst = false;
        if (curTid && curTid != selfTid)
            attachedCur = AttachThreadInput(selfTid, curTid, TRUE) != FALSE;
        if (dstTid && dstTid != selfTid && dstTid != curTid)
            attachedDst = AttachThreadInput(selfTid, dstTid, TRUE) != FALSE;

        BringWindowToTop(target);
        SetForegroundWindow(target);

        if (attachedDst)
            AttachThreadInput(selfTid, dstTid, FALSE);
        if (attachedCur)
            AttachThreadInput(selfTid, curTid, FALSE);
    }

    void refreshApps() {
        const HWND fg = GetForegroundWindow();
        if (fg && fg != hwnd_) {
            wchar_t cls[64]{};
            GetClassNameW(fg, cls, 64);
            if (wcscmp(cls, L"HyprwinBarWindow") != 0 && wcscmp(cls, L"HyprwinDockWindow") != 0)
                lastForeground_ = fg;
        }

        std::unordered_map<HWND, AppItem> live;
        std::vector<HWND>                 discovered;

        struct Ctx {
            std::unordered_map<HWND, AppItem>* live;
            std::vector<HWND>*                 discovered;
            HWND                               self;
            HWND                               fg;
            int                                visibleNormal = 0;
        } ctx{&live, &discovered, hwnd_, lastForeground_, 0};

        EnumWindows(
            [](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (h == c->self || !IsWindowVisible(h))
                    return TRUE;
                if (GetWindowTextLengthW(h) == 0)
                    return TRUE;
                const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW))
                    return TRUE;
                if (GetWindow(h, GW_OWNER) && !(ex & WS_EX_APPWINDOW))
                    return TRUE;
                DWORD cloaked = 0;
                if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
                    return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(h, cls, 64);
                if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"HyprwinBarWindow") == 0 ||
                    wcscmp(cls, L"HyprwinDockWindow") == 0 || wcscmp(cls, L"HyprwinClockWindow") == 0 ||
                    wcscmp(cls, L"HyprwinGuideCardWindow") == 0 || wcscmp(cls, L"HyprwinControlCenterWindow") == 0 ||
                    wcscmp(cls, L"HyprwinDesktopDrawerWindow") == 0 || wcscmp(cls, L"HyprwinMusicPopupWindow") == 0 ||
                    wcscmp(cls, L"HyprwinTrayPopupWindow") == 0 || wcscmp(cls, L"HyprwinSearchWindow") == 0 ||
                    wcscmp(cls, L"HyprwinAppLauncherWindow") == 0)
                    return TRUE;

                wchar_t title[128]{};
                GetWindowTextW(h, title, 128);
                AppItem item;
                item.hwnd      = h;
                item.title     = title;
                item.minimized = IsIconic(h) != FALSE;
                item.focused   = (h == c->fg && !item.minimized);
                item.hicon     = fetchWindowIcon(h);
                if (!item.minimized)
                    ++c->visibleNormal;
                c->live->emplace(h, std::move(item));
                c->discovered->push_back(h);
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));

        // Maintain strict, stable order:
        // 1) Keep existing HWNDs in their exact current slot if still alive.
        order_.erase(std::remove_if(order_.begin(), order_.end(), [&](HWND h) { return !live.contains(h); }), order_.end());
        // 2) Append only newly opened windows at the end (reversed from EnumWindows so oldest-first on startup).
        for (auto it = discovered.rbegin(); it != discovered.rend(); ++it) {
            if (std::find(order_.begin(), order_.end(), *it) == order_.end())
                order_.push_back(*it);
        }

        items_.clear();
        items_.reserve(order_.size());
        for (HWND h : order_)
            items_.push_back(std::move(live[h]));

        allMinimized_ = (ctx.visibleNormal == 0);
    }

    ID2D1Bitmap* bitmapForIcon(HICON hicon) {
        if (!hicon || !gui_.rt())
            return nullptr;
        auto it = bitmaps_.find(hicon);
        if (it != bitmaps_.end())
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

    void clearBitmaps() {
        for (auto& [k, b] : bitmaps_) {
            if (b)
                b->Release();
        }
        bitmaps_.clear();
    }

    void ensureFrameTimer(bool need) {
        if (need && !frameTimer_) {
            SetTimer(hwnd_, kFrameTimer, 16, nullptr);
            frameTimer_ = true;
        } else if (!need && frameTimer_) {
            KillTimer(hwnd_, kFrameTimer);
            frameTimer_ = false;
        }
    }

    void stepSlideAnimation() {
        const float target = wantVisible_ ? 1.f : 0.f;
        if (gui_.reduceMotion) {
            slideT_ = target;
        } else {
            const float speed = wantVisible_ ? 0.24f : 0.20f;
            slideT_ += (target - slideT_) * speed;
            if (std::fabs(target - slideT_) < 0.01f)
                slideT_ = target;
        }

        if (slideT_ <= 0.005f && !wantVisible_) {
            if (IsWindowVisible(hwnd_))
                ShowWindow(hwnd_, SW_HIDE);
            SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
            return;
        }

        const float eased = easeOutCubic(std::clamp(slideT_, 0.f, 1.f));
        const int   curY  = hiddenY_ + static_cast<int>(std::lround((shownY_ - hiddenY_) * eased));
        const BYTE  alpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(eased * 255.f)), 0, 255));
        SetLayeredWindowAttributes(hwnd_, 0, alpha, LWA_ALPHA);

        const UINT flags = SWP_NOACTIVATE | (IsWindowVisible(hwnd_) ? 0u : SWP_SHOWWINDOW);
        SetWindowPos(hwnd_, HWND_TOPMOST, targetX_, curY, targetW_, targetH_, flags);
        gui_.resize();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void pollVisibility() {
        if (isFullscreenForeground()) {
            wantVisible_ = false;
            if (IsWindowVisible(hwnd_)) {
                stepSlideAnimation();
                ensureFrameTimer(slideT_ > 0.005f);
            }
            return;
        }

        const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO    mi{sizeof(mi)};
        if (!GetMonitorInfoW(primary, &mi))
            return;

        POINT pt{};
        GetCursorPos(&pt);
        RECT wr{};
        GetWindowRect(hwnd_, &wr);
        const bool visible    = IsWindowVisible(hwnd_) != FALSE;
        const bool overDock   = visible && pt.x >= wr.left - 18 && pt.x <= wr.right + 18 && pt.y >= shownY_ - 14 && pt.y <= mi.rcMonitor.bottom;
        const bool nearBottom = pt.y >= mi.rcMonitor.bottom - 10 && pt.x >= mi.rcMonitor.left && pt.x <= mi.rcMonitor.right;
        const bool approaching = pt.y >= mi.rcMonitor.bottom - 48 && pt.x >= mi.rcMonitor.left && pt.x <= mi.rcMonitor.right;

        // Battery optimization: only enumerate all windows when the Dock is visible,
        // the cursor is approaching the bottom edge, or once every ~1.2s while idle.
        if (visible || approaching || (++idlePollTick_ % 8 == 0))
            refreshApps();

        wantVisible_ = allMinimized_ || nearBottom || overDock;

        const UINT dpi       = GetDpiForWindow(hwnd_);
        const int  slotCount = static_cast<int>(items_.size()) + 2; // Apps drawer + open apps + Settings
        const int  dipW      = std::clamp(slotCount * 50 + 36, 180, 980);
        const int  dipH      = 76; // includes compact hovered-app label bar at top
        targetW_             = MulDiv(dipW, dpi, 96);
        targetH_             = MulDiv(dipH, dpi, 96);

        const int bottomReserve = (config_.barEnabled && config_.barEdge == "bottom") ? MulDiv(config_.barSize + 12, dpi, 96) : MulDiv(10, dpi, 96);
        targetX_                = mi.rcMonitor.left + ((mi.rcMonitor.right - mi.rcMonitor.left) - targetW_) / 2;
        shownY_                 = mi.rcMonitor.bottom - targetH_ - bottomReserve;
        hiddenY_                = mi.rcMonitor.bottom + MulDiv(12, dpi, 96);

        const bool animatingSlide = std::fabs((wantVisible_ ? 1.f : 0.f) - slideT_) > 0.01f;
        if (wantVisible_ || animatingSlide || IsWindowVisible(hwnd_)) {
            stepSlideAnimation();
            if (animatingSlide)
                ensureFrameTimer(true);
        }
    }

    void paint() {
        gui_.tk = tokensFromTheme(config_.theme);
        if (!gui_.begin())
            return;
        if (bitmapGen_ != gui_.targetGen()) {
            clearBitmaps();
            bitmapGen_ = gui_.targetGen();
        }

        const float W = gui_.width(), H = gui_.height();
        gui_.fill({0, 0, W, H}, gui_.tk.bgElevated, radius::lg);
        gui_.stroke({0, 0, W, H}, withAlpha(gui_.tk.accent, 0.45f), radius::lg, 1.f);

        slotRects_.clear();
        const float slotW    = 46.f;
        const float gap      = 4.f;
        const float topLabel = 18.f;
        const int   total    = static_cast<int>(items_.size()) + 2;
        const float totalW   = total * slotW + (total - 1) * gap;
        float       x        = (W - totalW) * 0.5f;

        std::wstring hoveredLabel;

        // Apps Drawer / Launcher slot on the left end of the dock
        appsRect_ = {x, topLabel, slotW, H - topLabel - 4.f};
        const bool  aHot = gui_.hit(appsRect_);
        if (aHot)
            hoveredLabel = L"Aplicaciones y Buscador";
        const float ah = gui_.anim(998, aHot ? 1.f : 0.f);
        if (ah > 0.01f)
            gui_.fill({appsRect_.x + 2, appsRect_.y + 1, appsRect_.w - 4, appsRect_.h - 9},
                      withAlpha(gui_.tk.accent, 0.20f * ah), radius::md);
        gui_.icon({appsRect_.x, appsRect_.y + 1, appsRect_.w, appsRect_.h - 9}, fluent::kApps,
                  mix(gui_.tk.accent, gui_.tk.fgPrimary, 0.25f * ah), 21.f + 3.f * ah);
        x += slotW + gap;

        for (int i = 0; i < static_cast<int>(items_.size()); ++i) {
            const auto& item = items_[i];
            const Rect  slot{x, topLabel, slotW, H - topLabel - 4.f};
            slotRects_.push_back(slot);

            const bool  isHot = gui_.hit(slot);
            if (isHot)
                hoveredLabel = item.title;

            // Key animation by stable HWND-derived id so hover states stay attached to the app.
            const int   animId = 1000 + static_cast<int>(reinterpret_cast<std::uintptr_t>(item.hwnd) & 0x7FFF);
            const float h      = gui_.anim(animId, isHot ? 1.f : 0.f);
            if (h > 0.01f)
                gui_.fill({slot.x + 2, slot.y + 1, slot.w - 4, slot.h - 9}, withAlpha(gui_.tk.accent, 0.18f * h), radius::md);

            const float iconSz = 30.f + 5.f * h;
            const float ix     = slot.x + (slot.w - iconSz) * 0.5f;
            const float iy     = slot.y + 5.f - 2.f * h;
            if (ID2D1Bitmap* bmp = bitmapForIcon(item.hicon)) {
                const D2D1_RECT_F dest{ix, iy, ix + iconSz, iy + iconSz};
                gui_.rt()->DrawBitmap(bmp, dest, item.minimized ? 0.55f : 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                gui_.icon({ix, iy, iconSz, iconSz}, fluent::kWindow, gui_.tk.fgPrimary, 22.f);
            }

            // Status pill/dot: wide accent pill when focused, normal dot when open, dim ring when minimized.
            if (item.focused) {
                gui_.fill({slot.x + slot.w * 0.5f - 7.f, H - 7.5f, 14.f, 3.f}, gui_.tk.accent, 1.5f);
            } else {
                const Color dot = item.minimized ? withAlpha(gui_.tk.fgSecondary, 0.35f) : gui_.tk.fgSecondary;
                gui_.circle(slot.x + slot.w * 0.5f, H - 6.f, 2.2f, dot);
            }
            x += slotW + gap;
        }

        // Settings gear slot at the right end of the dock
        settingsRect_ = {x, topLabel, slotW, H - topLabel - 4.f};
        const bool  sHot = gui_.hit(settingsRect_);
        if (sHot)
            hoveredLabel = L"Hyprwin Settings";
        const float sh = gui_.anim(999, sHot ? 1.f : 0.f);
        if (sh > 0.01f)
            gui_.fill({settingsRect_.x + 2, settingsRect_.y + 1, settingsRect_.w - 4, settingsRect_.h - 9},
                      withAlpha(gui_.tk.accent, 0.18f * sh), radius::md);
        gui_.icon({settingsRect_.x, settingsRect_.y + 1, settingsRect_.w, settingsRect_.h - 9}, fluent::kSettings,
                  mix(gui_.tk.fgSecondary, gui_.tk.accent, sh), 20.f + 3.f * sh);

        // Top caption: hovered app title (or subtle hint when nothing is hovered)
        if (!hoveredLabel.empty()) {
            if (hoveredLabel.size() > 42)
                hoveredLabel = hoveredLabel.substr(0, 41) + L"\u2026";
            gui_.text({12.f, 2.f, W - 24.f, topLabel - 2.f}, hoveredLabel, gui_.tk.fgPrimary, type::caption, true, 1);
        } else {
            gui_.text({12.f, 2.f, W - 24.f, topLabel - 2.f}, L"Click: enfocar/minimizar \u00b7 Medio: cerrar",
                      withAlpha(gui_.tk.fgSecondary, 0.7f), type::caption - 1.f, false, 1);
        }

        const bool again = gui_.end() || std::fabs((wantVisible_ ? 1.f : 0.f) - slideT_) > 0.01f;
        ensureFrameTimer(again);
    }

    int hitSlot(float fx, float fy) const {
        for (std::size_t i = 0; i < slotRects_.size() && i < items_.size(); ++i) {
            if (slotRects_[i].contains(fx, fy))
                return static_cast<int>(i);
        }
        return -1;
    }

    void onLeftClick(float fx, float fy) {
        const int idx = hitSlot(fx, fy);
        if (idx >= 0) {
            const HWND target = items_[idx].hwnd;
            if (!IsWindow(target))
                return;

            const bool isMin = IsIconic(target) != FALSE;
            const bool isFg  = (!isMin && (GetForegroundWindow() == target || lastForeground_ == target));

            if (isMin) {
                focusWindowReliably(target);
                lastForeground_ = target;
            } else if (isFg) {
                // Native minimize command: works reliably across Win32, Chrome, Electron, UWP.
                PostMessageW(target, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                if (lastForeground_ == target)
                    lastForeground_ = nullptr;
            } else {
                focusWindowReliably(target);
                lastForeground_ = target;
            }
            pollVisibility();
            return;
        }
        if (appsRect_.contains(fx, fy) && onOpenApps) {
            onOpenApps();
            return;
        }
        if (settingsRect_.contains(fx, fy) && onOpenSettings)
            onOpenSettings();
    }

    void onMiddleClick(float fx, float fy) {
        const int idx = hitSlot(fx, fy);
        if (idx >= 0) {
            const HWND target = items_[idx].hwnd;
            if (IsWindow(target))
                PostMessageW(target, WM_CLOSE, 0, 0);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Dock*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<Dock*>(cs->lpCreateParams);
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
            case WM_MOUSEMOVE: {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSELEAVE:
                self->gui_.mx = self->gui_.my = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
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
            case WM_TIMER:
                if (wp == kPollTimer)
                    self->pollVisibility();
                else if (wp == kFrameTimer) {
                    self->stepSlideAnimation();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND                          hwnd_           = nullptr;
    HWND                          lastForeground_ = nullptr;
    hw::Config                    config_;
    Gui                           gui_;
    bool                          frameTimer_   = false;
    bool                          allMinimized_ = false;
    bool                          wantVisible_  = false;
    int                           idlePollTick_ = 0;
    float                         slideT_       = 0.f;
    int                           targetX_ = 0, shownY_ = 0, hiddenY_ = 0, targetW_ = 320, targetH_ = 76;
    std::vector<HWND>             order_;
    std::vector<AppItem>          items_;
    std::vector<Rect>             slotRects_;
    Rect                          appsRect_{};
    Rect                          settingsRect_{};
    std::map<HICON, ID2D1Bitmap*> bitmaps_;
    std::uint32_t                 bitmapGen_ = 0;
};

} // namespace hw::ui
