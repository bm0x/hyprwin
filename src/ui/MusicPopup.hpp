// Animated floating Music Player mini-card toggled from hyprbar's Now Playing pill.
//
// Smoothly slides + fades in on open and slides + fades out on close
// (easeOutCubic at 60 fps, respects Windows reduce-motion setting).
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class MusicPopup {
public:
    std::function<void(WORD)> onMediaKey;
    std::function<void()>     onFocusPlayer;

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinMusicPopupWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Music", WS_POPUP, 0, 0, 316,
                                134, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        if (hwnd_) {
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

    void setNowPlaying(const std::wstring& title) {
        if (nowPlaying_ != title) {
            nowPlaying_ = title;
            if (hwnd_ && IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setReduceMotion(bool r) { gui_.reduceMotion = r; }

    bool isVisible() const { return wantOpen_; }

    void toggle(HMONITOR monitor, int anchorCenterX) {
        if (!hwnd_)
            return;
        if (wantOpen_) {
            closeAnimated();
            return;
        }
        openAnimated(monitor, anchorCenterX);
    }

    void openAnimated(HMONITOR monitor, int anchorCenterX) {
        if (!hwnd_)
            return;

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(monitor, &mi))
            return;

        const UINT dpi  = GetDpiForWindow(hwnd_);
        targetW_        = MulDiv(316, dpi, 96);
        targetH_        = MulDiv(134, dpi, 96);
        const int padX  = MulDiv(12, dpi, 96);
        const int barH  = MulDiv(config_.barSize + 12, dpi, 96);
        const int slide = MulDiv(12, dpi, 96);

        targetX_ = std::clamp(anchorCenterX - targetW_ / 2, static_cast<int>(mi.rcMonitor.left) + padX,
                              static_cast<int>(mi.rcMonitor.right) - targetW_ - padX);
        if (config_.barEdge == "bottom") {
            shownY_  = mi.rcMonitor.bottom - targetH_ - barH;
            hiddenY_ = shownY_ + slide;
        } else {
            shownY_  = mi.rcMonitor.top + barH;
            hiddenY_ = shownY_ - slide;
        }

        wantOpen_ = true;
        stepAnim();
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        ensureTimer(true);
    }

    void closeAnimated() {
        if (!hwnd_ || !wantOpen_)
            return;
        wantOpen_ = false;
        stepAnim();
        ensureTimer(animT_ > 0.005f);
    }

    void hideImmediate() {
        wantOpen_ = false;
        animT_    = 0.f;
        ensureTimer(false);
        if (hwnd_)
            ShowWindow(hwnd_, SW_HIDE);
    }

private:
    static constexpr UINT_PTR kFrameTimer = 1;

    void ensureTimer(bool on) {
        if (on && !frameTimer_) {
            SetTimer(hwnd_, kFrameTimer, 16, nullptr);
            frameTimer_ = true;
        } else if (!on && frameTimer_) {
            KillTimer(hwnd_, kFrameTimer);
            frameTimer_ = false;
        }
    }

    void stepAnim() {
        const float target = wantOpen_ ? 1.f : 0.f;
        if (gui_.reduceMotion) {
            animT_ = target;
        } else {
            animT_ += (target - animT_) * (wantOpen_ ? 0.28f : 0.24f);
            if (std::fabs(target - animT_) < 0.01f)
                animT_ = target;
        }

        if (animT_ <= 0.005f && !wantOpen_) {
            if (IsWindowVisible(hwnd_))
                ShowWindow(hwnd_, SW_HIDE);
            SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
            return;
        }

        const float eased = easeOutCubic(std::clamp(animT_, 0.f, 1.f));
        const int   curY  = hiddenY_ + static_cast<int>(std::lround((shownY_ - hiddenY_) * eased));
        const BYTE  alpha = static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(eased * 242.f)), 0, 242));
        SetLayeredWindowAttributes(hwnd_, 0, alpha, LWA_ALPHA);

        const UINT flags = (IsWindowVisible(hwnd_) ? SWP_NOACTIVATE : SWP_SHOWWINDOW) | SWP_NOSIZE;
        if (!IsWindowVisible(hwnd_)) {
            SetWindowPos(hwnd_, HWND_TOPMOST, targetX_, curY, targetW_, targetH_, SWP_SHOWWINDOW);
            gui_.resize();
        } else {
            SetWindowPos(hwnd_, HWND_TOPMOST, targetX_, curY, 0, 0, flags);
        }
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void paint() {
        auto& g = gui_;
        g.tk    = tokensFromTheme(config_.theme);
        if (!g.begin())
            return;

        const float W = g.width(), H = g.height();
        g.fill({0, 0, W, H}, g.tk.bgElevated, radius::lg);
        g.stroke({0, 0, W, H}, withAlpha(g.tk.accent, 0.45f), radius::lg, 1.2f);

        bool doFocusPlayer = false;
        WORD pendingMedia  = 0;

        // Art tile (left) — clickable to focus player
        const Rect  art{12.f, 12.f, 76.f, 76.f};
        const float ah = g.anim(10, g.hit(art) ? 1.f : 0.f);
        g.fill(art, withAlpha(g.tk.accent, 0.16f + 0.12f * ah), radius::md);
        g.stroke(art, withAlpha(g.tk.accent, 0.45f + 0.35f * ah), radius::md);
        g.icon(art, fluent::kMusicNote, g.tk.accent, 30.f);
        if (clickPending_ && g.hit(art))
            doFocusPlayer = true;

        // Track & artist
        std::wstring track  = nowPlaying_.empty() ? L"Sin reproducci\u00f3n" : nowPlaying_;
        std::wstring artist = nowPlaying_.empty() ? L"Reproductor en pausa" : L"Clic en la car\u00e1tula para enfocar";
        if (const auto sep = nowPlaying_.find(L" - "); sep != std::wstring::npos) {
            artist = nowPlaying_.substr(0, sep);
            track  = nowPlaying_.substr(sep + 3);
        }
        const Rect textArea{98.f, 18.f, W - 110.f, 56.f};
        g.pushClip(textArea);
        g.text({textArea.x, 22.f, textArea.w, 24.f}, track, g.tk.fgPrimary, type::section, true, 0);
        g.text({textArea.x, 48.f, textArea.w, 20.f}, artist, g.tk.fgSecondary, type::caption, false, 0);
        g.popClip();

        // Centered Prev / Play-Pause / Next buttons
        const float btnSz = 30.f;
        const float bx    = (W - (3 * btnSz + 2 * 18.f)) * 0.5f;
        const float by    = H - 38.f;
        static constexpr wchar_t kIcons[3] = {fluent::kPrevious, fluent::kPlay, fluent::kNext};
        static constexpr WORD    kVks[3]   = {VK_MEDIA_PREV_TRACK, VK_MEDIA_PLAY_PAUSE, VK_MEDIA_NEXT_TRACK};
        for (int i = 0; i < 3; ++i) {
            const Rect  br{bx + i * (btnSz + 18.f), by, btnSz, btnSz};
            const float h = g.anim(20 + i, g.hit(br) ? 1.f : 0.f);
            if (i == 1)
                g.fill(br, mix(g.tk.accent, g.tk.fgPrimary, 0.12f * h), btnSz * 0.5f);
            else if (h > 0.01f)
                g.fill(br, withAlpha(g.tk.accent, 0.18f * h), btnSz * 0.5f);
            g.icon(br, kIcons[i], i == 1 ? g.tk.accentFg : mix(g.tk.fgPrimary, g.tk.accent, h), 16.f);
            if (clickPending_ && g.hit(br))
                pendingMedia = kVks[i];
        }

        clickPending_ = false;
        const bool animMoving = std::fabs((wantOpen_ ? 1.f : 0.f) - animT_) > 0.01f;
        const bool again      = g.end() || animMoving;
        ensureTimer(again);

        // Execute actions ONLY AFTER g.end() so SetForegroundWindow / WM_ACTIVATE
        // can never re-enter Direct2D while BeginDraw() is open.
        if (doFocusPlayer) {
            closeAnimated();
            if (onFocusPlayer)
                onFocusPlayer();
        } else if (pendingMedia && onMediaKey) {
            onMediaKey(pendingMedia);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<MusicPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<MusicPopup*>(cs->lpCreateParams);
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
                    self->closeAnimated();
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE)
                    self->closeAnimated();
                return 0;
            case WM_MOUSEMOVE: {
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONUP: {
                const float s       = self->gui_.scale();
                self->gui_.mx       = GET_X_LPARAM(lp) / s;
                self->gui_.my       = GET_Y_LPARAM(lp) / s;
                self->clickPending_ = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                return 0;
            }
            case WM_TIMER:
                if (wp == kFrameTimer) {
                    self->stepAnim();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND         hwnd_ = nullptr;
    hw::Config   config_;
    Gui          gui_;
    std::wstring nowPlaying_;
    bool         wantOpen_     = false;
    bool         frameTimer_   = false;
    bool         clickPending_ = false;
    float        animT_        = 0.f;
    int          targetX_ = 0, shownY_ = 0, hiddenY_ = 0, targetW_ = 316, targetH_ = 134;
};

} // namespace hw::ui
