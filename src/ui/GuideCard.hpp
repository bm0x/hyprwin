// Compact semi-transparent desktop Shortcuts Guide card.
//
// Shown on the bare desktop (bottom-left, behind normal windows) during the
// user's first sessions so they can learn Hyprwin shortcuts without the full
// shell popping up. Includes a "No volver a mostrar" checkbox persisted in
// hyprwin.conf (`shell:show_guide = false`).
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <functional>
#include <string>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class GuideCard {
public:
    std::function<void()> onDontShowAgain;

    bool create(HINSTANCE instance, const RECT& workArea) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinGuideCardWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        const UINT dpi = GetDpiForSystem();
        const int  w   = MulDiv(324, dpi, 96);
        const int  h   = MulDiv(212, dpi, 96);
        const int  x   = workArea.left + MulDiv(24, dpi, 96);
        const int  y   = workArea.bottom - h - MulDiv(24, dpi, 96);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"Hyprwin Guide", WS_POPUP, x, y, w, h,
                                nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        // Semi-transparent (~88% opacity) so the wallpaper subtly breathes through.
        SetLayeredWindowAttributes(hwnd_, 0, 224, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setTheme(const hw::Theme& theme) {
        theme_  = theme;
        gui_.tk = tokensFromTheme(theme_);
        if (hwnd_) {
            const COLORREF border = RGB((theme_.accent >> 16) & 0xFF, (theme_.accent >> 8) & 0xFF, theme_.accent & 0xFF);
            DwmSetWindowAttribute(hwnd_, 34, &border, sizeof(border));
            if (IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setEnabled(bool enabled) {
        enabled_ = enabled;
        if (!enabled_)
            hide();
    }

    void setVisible(bool wantVisible) {
        if (!hwnd_)
            return;
        if (wantVisible && enabled_ && !dismissedSession_) {
            ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
            SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            ShowWindow(hwnd_, SW_HIDE);
        }
    }

    void hide() {
        if (hwnd_)
            ShowWindow(hwnd_, SW_HIDE);
    }

private:
    void paint() {
        gui_.tk = tokensFromTheme(theme_);
        if (!gui_.begin())
            return;

        const float W = gui_.width(), H = gui_.height();
        gui_.fill({0, 0, W, H}, gui_.tk.bgSurface, radius::md);
        gui_.stroke({0, 0, W, H}, withAlpha(gui_.tk.accent, 0.35f), radius::md, 1.f);

        // Left accent bar
        gui_.fill({1.f, 14.f, 3.f, H - 28.f}, gui_.tk.accent, 1.5f);

        // Header + dismiss X
        gui_.text({16.f, 10.f, W - 52.f, 22.f}, L"Atajos de Hyprwin", gui_.tk.accent, type::section, true, 0);
        closeRect_ = {W - 32.f, 8.f, 24.f, 24.f};
        if (gui_.hit(closeRect_))
            gui_.fill(closeRect_, gui_.tk.hover, radius::sm);
        gui_.icon(closeRect_, fluent::kDismiss, gui_.hit(closeRect_) ? gui_.tk.fgPrimary : gui_.tk.fgSecondary, 13.f);

        // Shortcuts list
        struct Row { const wchar_t* keys; const wchar_t* desc; };
        static constexpr Row kRows[] = {
            {L"Ctrl+Alt+S",       L"Panel y Ajustes"},
            {L"Ctrl+Alt+Espacio", L"Buscador global"},
            {L"Shift + Cursor",   L"Redimensionar / mover"},
            {L"Ctrl+Alt+1..9",    L"Cambiar workspace"},
            {L"Ctrl+Alt+T",       L"Pausar / activar tiling"},
        };

        float y = 38.f;
        for (const auto& row : kRows) {
            const Rect pill{16.f, y + 2.f, 128.f, 20.f};
            gui_.fill(pill, gui_.tk.bgElevated, 4.f);
            gui_.stroke(pill, gui_.tk.borderSubtle, 4.f, 1.f);
            gui_.text(pill, row.keys, gui_.tk.fgPrimary, type::caption, true, 1);
            gui_.text({152.f, y, W - 164.f, 24.f}, row.desc, gui_.tk.fgSecondary, type::caption, false, 0);
            y += 26.f;
        }

        // Divider + "No volver a mostrar" checkbox
        gui_.fill({16.f, H - 36.f, W - 32.f, 1.f}, gui_.tk.borderSubtle);
        checkRect_ = {16.f, H - 30.f, W - 32.f, 22.f};
        const bool hotCheck = gui_.hit(checkRect_);
        const Rect box{16.f, H - 27.f, 16.f, 16.f};
        gui_.fill(box, dontShow_ ? gui_.tk.accent : gui_.tk.bgBase, 4.f);
        gui_.stroke(box, hotCheck || dontShow_ ? gui_.tk.accent : gui_.tk.fgSecondary, 4.f, 1.2f);
        if (dontShow_)
            gui_.text(box, L"\u2713", gui_.tk.accentFg, type::caption, true, 1);
        gui_.text({38.f, H - 30.f, W - 54.f, 22.f}, L"No volver a mostrar", hotCheck ? gui_.tk.fgPrimary : gui_.tk.fgSecondary,
                  type::caption, false, 0);

        gui_.end();
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<GuideCard*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<GuideCard*>(cs->lpCreateParams);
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
                const float s  = self->gui_.scale();
                const float fx = GET_X_LPARAM(lp) / s;
                const float fy = GET_Y_LPARAM(lp) / s;
                if (self->closeRect_.contains(fx, fy)) {
                    self->dismissedSession_ = true;
                    self->hide();
                } else if (self->checkRect_.contains(fx, fy)) {
                    self->dontShow_ = true;
                    self->enabled_  = false;
                    if (self->onDontShowAgain)
                        self->onDontShowAgain();
                    self->hide();
                }
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND      hwnd_             = nullptr;
    hw::Theme theme_;
    Gui       gui_;
    bool      enabled_          = true;
    bool      dismissedSession_ = false;
    bool      dontShow_         = false;
    Rect      closeRect_{};
    Rect      checkRect_{};
};

} // namespace hw::ui
