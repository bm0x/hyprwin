// Direct2D / DirectWrite immediate-mode UI toolkit. Anti-aliased rounded
// shapes, DirectWrite text, and per-widget animated state, all styled from
// ui::Tokens. Coordinates are DIPs (the render target is DPI-aware).
#pragma once

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "ui/Tokens.hpp"
#include "ui/FontLoader.hpp"

namespace hw::ui {

template <class T> struct ComPtr {
    T* p = nullptr;
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
    ~ComPtr() { reset(); }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    T** put() { reset(); return &p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct Rect { float x, y, w, h; bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; } };

class Gui {
public:
    Tokens tk;
    bool   reduceMotion = false;

    // Input, filled by the window procedure.
    float mx = -1, my = -1;
    bool  down = false, downEdge = false;

    bool init(HWND hwnd) {
        hwnd_ = hwnd;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_ID2D1Factory, nullptr,
                                     reinterpret_cast<void**>(factory_.put()))))
            return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dw_.put()))))
            return false;
        pickFont();
        return true;
    }

    float scale() const { return dpi_ / 96.f; }

    void resize() {
        if (!hwnd_ || !IsWindow(hwnd_)) return;
        RECT rc{}; GetClientRect(hwnd_, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) return;
        dpi_ = std::max(96.f, static_cast<float>(GetDpiForWindow(hwnd_)));
        if (rt_) {
            rt_->SetDpi(dpi_, dpi_);
            if (FAILED(rt_->Resize(D2D1_SIZE_U{UINT32(rc.right), UINT32(rc.bottom)})))
                resetTarget();
        }
        w_ = rc.right / scale(); h_ = rc.bottom / scale();
    }
    void resetTarget() { brush_.reset(); rt_.reset(); ++targetGen_; }
    std::uint32_t targetGen() const { return targetGen_; }
    float width() const { return w_; }
    float height() const { return h_; }

    // --- frame ---
    bool begin() {
        if (!hwnd_ || !IsWindow(hwnd_) || !factory_) return false;
        if (!rt_) {
            RECT rc{}; GetClientRect(hwnd_, &rc);
            if (rc.right <= 0 || rc.bottom <= 0) return false;
            dpi_ = std::max(96.f, static_cast<float>(GetDpiForWindow(hwnd_)));
            D2D1_RENDER_TARGET_PROPERTIES rp{};
            rp.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
            rp.pixelFormat = {DXGI_FORMAT_UNKNOWN, D2D1_ALPHA_MODE_UNKNOWN};
            D2D1_HWND_RENDER_TARGET_PROPERTIES hp{hwnd_, D2D1_SIZE_U{UINT32(rc.right), UINT32(rc.bottom)}, D2D1_PRESENT_OPTIONS_NONE};
            if (FAILED(factory_->CreateHwndRenderTarget(rp, hp, rt_.put()))) return false;
            rt_->SetDpi(dpi_, dpi_);
            D2D1_COLOR_F c{1, 1, 1, 1};
            rt_->CreateSolidColorBrush(c, brush_.put());
            ++targetGen_;
            w_ = rc.right / scale(); h_ = rc.bottom / scale();
        }
        const DWORD now = GetTickCount();
        dt_ = last_ ? std::min(0.05f, (now - last_) / 1000.f) : 0.016f;
        last_ = now;
        animating_ = false;
        rt_->BeginDraw();
        rt_->Clear(col(tk.bgBase));
        return true;
    }

    // Returns true when another frame is needed (animations in flight).
    bool end() {
        if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) resetTarget();
        downEdge = false;
        if (!down) active_ = 0;
        return animating_;
    }

    // --- primitives ---
    void fill(Rect r, Color c, float rad = 0) {
        brush_->SetColor(col(c));
        if (rad > 0) rt_->FillRoundedRectangle(rr(r, rad), brush_.p);
        else rt_->FillRectangle(rc(r), brush_.p);
    }
    void stroke(Rect r, Color c, float rad = 0, float wd = 1) {
        brush_->SetColor(col(c));
        r = {r.x + wd / 2, r.y + wd / 2, r.w - wd, r.h - wd};
        rt_->DrawRoundedRectangle(rr(r, rad), brush_.p, wd);
    }
    void circle(float cx, float cy, float rad, Color c) {
        brush_->SetColor(col(c));
        rt_->FillEllipse(D2D1_ELLIPSE{{cx, cy}, rad, rad}, brush_.p);
    }
    void text(Rect r, const std::wstring& s, Color c, float size = type::body, bool bold = false, int align = 0,
              bool vcenter = true) {
        IDWriteTextFormat* f = format(size, bold, align, vcenter);
        if (!f) return;
        brush_->SetColor(col(c));
        rt_->DrawText(s.c_str(), UINT32(s.size()), f, rc(r), brush_.p, D2D1_DRAW_TEXT_OPTIONS_NONE);
    }

    // Draws a single glyph from Microsoft Fluent UI System Icons (bundled TTF).
    void icon(Rect r, wchar_t glyph, Color c, float size = 16.f) {
        if (iconFont_.empty()) return;
        const int key = 900000 + int(size * 10);
        auto it = fmts_.find(key);
        if (it == fmts_.end()) {
            ComPtr<IDWriteTextFormat> f;
            if (FAILED(dw_->CreateTextFormat(iconFont_.c_str(), iconBundled_ ? bundled_.p : nullptr,
                                             DWRITE_FONT_WEIGHT_REGULAR, DWRITE_FONT_STYLE_NORMAL,
                                             DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", f.put())))
                return;
            f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            it = fmts_.emplace(key, std::move(f)).first;
        }
        brush_->SetColor(col(c));
        const wchar_t buf[2] = {glyph, L'\0'};
        rt_->DrawText(buf, 1, it->second.p, rc(r), brush_.p, D2D1_DRAW_TEXT_OPTIONS_NONE);
    }

    void line(float x1, float y1, float x2, float y2, Color c, float wd = 1) {
        brush_->SetColor(col(c));
        rt_->DrawLine(D2D1_POINT_2F{x1, y1}, D2D1_POINT_2F{x2, y2}, brush_.p, wd);
    }
    void pushClip(Rect r) { rt_->PushAxisAlignedClip(rc(r), D2D1_ANTIALIAS_MODE_ALIASED); }
    void popClip() { rt_->PopAxisAlignedClip(); }
    void translate(float dx, float dy) { rt_->SetTransform(D2D1::Matrix3x2F::Translation(dx, dy)); }
    void resetTransform() { rt_->SetTransform(D2D1::Matrix3x2F::Identity()); }

    // Text measurement in DIPs (works before the first frame; trailing spaces count).
    float textWidth(const std::wstring& s, float size = type::body, bool bold = false) {
        if (s.empty()) return 0;
        IDWriteTextFormat* f = format(size, bold, 0, true);
        if (!f) return 0;
        ComPtr<IDWriteTextLayout> l;
        if (FAILED(dw_->CreateTextLayout(s.c_str(), UINT32(s.size()), f, 10000.f, 100.f, l.put()))) return 0;
        DWRITE_TEXT_METRICS m{};
        l->GetMetrics(&m);
        return m.widthIncludingTrailingWhitespace;
    }
    float cellWidth(float size = type::body, bool bold = false) { return textWidth(L"MMMMMMMMMM", size, bold) / 10.f; }

    // --- animation ---
    void setAnim(int id, float v) { anims_[id] = v; }
    float anim(int id, float target) {
        float& v = anims_.try_emplace(id, target).first->second;
        if (reduceMotion) { v = target; return v; }
        const float k = 1.f - std::exp(-dt_ * 22.f);
        v += (target - v) * k;
        if (std::fabs(target - v) < 0.003f) v = target; else animating_ = true;
        return v;
    }

    // --- widgets ---
    bool button(int id, Rect r, const std::wstring& label, bool primary = false) {
        const bool hot = hit(r);
        const float h = anim(id, hot ? (down && active_ == id ? 2.f : 1.f) : 0.f);
        Color base = primary ? tk.accent : tk.bgElevated;
        Color fgc  = primary ? tk.accentFg : tk.fgPrimary;
        fill(r, mix(base, primary ? tk.fgPrimary : tk.fgPrimary, std::min(h, 1.f) * 0.10f + std::max(0.f, h - 1.f) * 0.08f), radius::sm);
        if (!primary) stroke(r, tk.borderSubtle, radius::sm);
        text(r, label, fgc, type::body, primary, 1);
        return clicked(id, r);
    }

    bool toggle(int id, Rect r, const std::wstring& label, bool& value) {
        const float t = anim(id + 100000, value ? 1.f : 0.f);
        const float h = anim(id, hit(r) ? 1.f : 0.f);
        text({r.x, r.y, r.w - 52, r.h}, label, tk.fgPrimary);
        Rect sw{r.x + r.w - 40, r.y + (r.h - 22) / 2, 40, 22};
        fill(sw, mix(mix(tk.bgElevated, tk.fgSecondary, 0.35f), tk.accent, t), 11);
        stroke(sw, withAlpha(tk.fgPrimary, 0.10f + 0.08f * h), 11);
        circle(sw.x + 11 + 18 * t, sw.y + 11, 8, mix(tk.fgPrimary, tk.accentFg, t));
        if (clicked(id, r)) { value = !value; return true; }
        return false;
    }

    // label on the left, [-] value [+] on the right
    bool stepper(int id, Rect r, const std::wstring& label, int& v, int lo, int hi, int step = 1) {
        text({r.x, r.y, r.w - 124, r.h}, label, tk.fgPrimary);
        Rect m{r.x + r.w - 116, r.y + 2, 28, r.h - 4}, p{r.x + r.w - 28, r.y + 2, 28, r.h - 4};
        text({m.x + 28, r.y, 60, r.h}, std::to_wstring(v), tk.fgPrimary, type::body, true, 1);
        bool changed = false;
        if (button(id, m, L"\u2212") && v > lo) { v = std::max(lo, v - step); changed = true; }
        if (button(id + 1, p, L"+") && v < hi) { v = std::min(hi, v + step); changed = true; }
        return changed;
    }

    bool segmented(int id, Rect r, const std::vector<std::wstring>& opts, int& sel) {
        fill(r, tk.bgElevated, radius::sm);
        const float cw = r.w / opts.size();
        const float pos = anim(id + 100000, float(sel));
        fill({r.x + 2 + pos * cw, r.y + 2, cw - 4, r.h - 4}, tk.accent, radius::sm - 2);
        bool changed = false;
        for (size_t i = 0; i < opts.size(); ++i) {
            Rect cell{r.x + i * cw, r.y, cw, r.h};
            const float sel01 = 1.f - std::min(1.f, std::fabs(pos - float(i)));
            text(cell, opts[i], mix(tk.fgPrimary, tk.accentFg, sel01), type::body, sel01 > 0.5f, 1);
            if (clicked(id + 1 + int(i), cell) && sel != int(i)) { sel = int(i); changed = true; }
        }
        return changed;
    }

    // returns true on every change while dragging
    bool slider(int id, Rect r, float& v, float lo, float hi) {
        Rect track{r.x, r.y + r.h / 2 - 3, r.w, 6};
        if (hit(r) && downEdge) active_ = id;
        bool changed = false;
        if (active_ == id && down) {
            const float nv = lo + std::clamp((mx - r.x) / r.w, 0.f, 1.f) * (hi - lo);
            if (nv != v) { v = nv; changed = true; }
        }
        const float t = (v - lo) / (hi - lo);
        const float h = anim(id, (hit(r) || active_ == id) ? 1.f : 0.f);
        fill(track, tk.bgElevated, 3);
        fill({track.x, track.y, track.w * t, track.h}, tk.accent, 3);
        circle(r.x + r.w * t, r.y + r.h / 2, 7 + 2 * h, tk.fgPrimary);
        return changed;
    }

    bool swatch(int id, Rect r, const std::wstring& label, std::uint32_t value) {
        const float h = anim(id, hit(r) ? 1.f : 0.f);
        fill(r, mix(tk.bgSurface, tk.fgPrimary, 0.06f * h), radius::sm);
        stroke(r, tk.borderSubtle, radius::sm);
        fill({r.x + 8, r.y + (r.h - 18) / 2, 18, 18}, rgb(value), 5);
        stroke({r.x + 8, r.y + (r.h - 18) / 2, 18, 18}, withAlpha(tk.fgPrimary, 0.25f), 5);
        text({r.x + 36, r.y, r.w - 36, r.h}, label, tk.fgPrimary, type::body);
        wchar_t hex[16]; swprintf(hex, 16, L"#%06x", value & 0xFFFFFF);
        text({r.x, r.y, r.w - 10, r.h}, hex, tk.fgSecondary, type::caption, false, 2);
        return clicked(id, r);
    }

    Rect card(Rect r, const std::wstring& title) {
        fill(r, tk.bgSurface, radius::md);
        stroke(r, tk.borderSubtle, radius::md);
        text({r.x + sp::lg, r.y + sp::md, r.w - 2 * sp::lg, 22}, title, tk.accent, type::section, true);
        return {r.x + sp::lg, r.y + sp::md + 30, r.w - 2 * sp::lg, r.h - 30 - sp::md * 2};
    }

    bool hit(Rect r) const { return r.contains(mx, my); }
    const std::wstring& fontName() const { return font_; }
    ID2D1Factory* d2d() const { return factory_.p; }
    ID2D1HwndRenderTarget* rt() const { return rt_.p; }
    IDWriteFactory* dwrite() const { return dw_.p; }
    IDWriteFontCollection* bundledFonts() const { return bundled_.p; }

private:
    bool clicked(int id, Rect r) {
        if (hit(r) && downEdge) active_ = id;
        return !down && active_ == id && hit(r);
    }
    static D2D1_COLOR_F col(Color c) { return {c.r, c.g, c.b, c.a}; }
    static D2D1_RECT_F rc(Rect r) { return {r.x, r.y, r.x + r.w, r.y + r.h}; }
    static D2D1_ROUNDED_RECT rr(Rect r, float rad) { return {rc(r), rad, rad}; }

    void pickFont() {
        bundled_.p = loadBundledFonts(dw_.p);
        if (bundled_) {
            // Check bundled Microsoft Fluent UI System Icons first.
            for (const wchar_t* iname : {L"FluentSystemIcons-Regular", L"FluentSystemIcons"}) {
                UINT32 ii; BOOL iex = FALSE;
                if (SUCCEEDED(bundled_->FindFamilyName(iname, &ii, &iex)) && iex) {
                    iconFont_ = iname;
                    iconBundled_ = true;
                    break;
                }
            }
            UINT32 bi; BOOL bexists = FALSE;
            if (SUCCEEDED(bundled_->FindFamilyName(L"JetBrainsMono Nerd Font", &bi, &bexists)) && bexists) {
                font_ = L"JetBrainsMono Nerd Font";
                return;
            }
        }
        ComPtr<IDWriteFontCollection> coll;
        dw_->GetSystemFontCollection(coll.put(), FALSE);
        if (iconFont_.empty() && coll) {
            UINT32 ii; BOOL iex = FALSE;
            if (SUCCEEDED(coll->FindFamilyName(L"Segoe Fluent Icons", &ii, &iex)) && iex)
                iconFont_ = L"Segoe Fluent Icons";
        }
        for (const wchar_t* name : {L"JetBrainsMono Nerd Font", L"JetBrainsMono NF", L"Cascadia Mono", L"Consolas"}) {
            UINT32 idx; BOOL exists = FALSE;
            if (coll && SUCCEEDED(coll->FindFamilyName(name, &idx, &exists)) && exists) { font_ = name; return; }
        }
        font_ = L"Segoe UI";
    }

    IDWriteTextFormat* format(float size, bool bold, int align, bool vcenter) {
        const int key = int(size * 10) * 100 + (bold ? 10 : 0) + align * 2 + (vcenter ? 1 : 0);
        auto it = fmts_.find(key);
        if (it == fmts_.end()) {
            ComPtr<IDWriteTextFormat> f;
            if (FAILED(dw_->CreateTextFormat(font_.c_str(), bundled_.p, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_REGULAR,
                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", f.put())))
                return nullptr;
            f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
            f->SetParagraphAlignment(vcenter ? DWRITE_PARAGRAPH_ALIGNMENT_CENTER : DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
            f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            it = fmts_.emplace(key, std::move(f)).first;
        }
        return it->second.p;
    }

    HWND  hwnd_ = nullptr;
    float dpi_ = 96, w_ = 0, h_ = 0, dt_ = 0.016f;
    DWORD last_ = 0;
    int   active_ = 0;
    bool  animating_ = false;
    std::uint32_t targetGen_ = 0;
    std::wstring font_;
    std::wstring iconFont_;
    bool         iconBundled_ = false;
    ComPtr<IDWriteFontCollection> bundled_;
    ComPtr<ID2D1Factory> factory_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    std::map<int, float> anims_;
    std::map<int, ComPtr<IDWriteTextFormat>> fmts_;
};

} // namespace hw::ui
