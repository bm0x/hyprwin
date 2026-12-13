// Design tokens (see docs/DESIGN-GUIDE.md). Pure data + math: no Win32/D2D
// dependency so it can be unit-tested. Every UI surface must take its colors,
// radii, spacing and motion curves from here.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "core/Config.hpp"

namespace hw::ui {

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
};

inline Color rgb(std::uint32_t v, float a = 1.f) {
    return {((v >> 16) & 0xFF) / 255.f, ((v >> 8) & 0xFF) / 255.f, (v & 0xFF) / 255.f, a};
}

inline Color mix(Color x, Color y, float t) {
    return {x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, x.a + (y.a - x.a) * t};
}

inline Color withAlpha(Color c, float a) { c.a = a; return c; }

inline float luminance(Color c) {
    auto lin = [](float v) { return v <= 0.03928f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
    return 0.2126f * lin(c.r) + 0.7152f * lin(c.g) + 0.0722f * lin(c.b);
}

inline float contrast(Color a, Color b) {
    const float la = luminance(a), lb = luminance(b);
    return (std::max(la, lb) + 0.05f) / (std::min(la, lb) + 0.05f);
}

// Semantic colors derived from the user's theme:* keys.
struct Tokens {
    Color bgBase, bgSurface, bgElevated;
    Color fgPrimary, fgSecondary, fgDisabled;
    Color accent, accentFg;
    Color borderSubtle;
    Color ok, warn, error;
    Color hover, press;
};

inline Tokens tokensFromTheme(const Theme& t) {
    Tokens k;
    const Color bg = rgb(t.bg), fg = rgb(t.fg), white{1, 1, 1, 1}, black{0, 0, 0, 1};
    const bool  dark = luminance(bg) < 0.4f;
    const Color lift = dark ? white : black;

    k.bgBase     = bg;
    k.bgSurface  = mix(bg, lift, 0.04f);
    k.bgElevated = mix(bg, lift, 0.08f);
    k.fgPrimary  = fg;
    k.fgSecondary = mix(fg, bg, 0.35f);
    k.fgDisabled = mix(fg, bg, 0.6f);
    k.accent     = rgb(t.accent);
    k.accentFg   = contrast(k.accent, black) >= contrast(k.accent, white) ? black : white;
    k.borderSubtle = withAlpha(fg, 0.12f);
    k.ok    = rgb(0x9ece6a);
    k.warn  = rgb(0xe0af68);
    k.error = rgb(0xf7768e);
    k.hover = withAlpha(lift, 0.08f);
    k.press = withAlpha(lift, 0.14f);
    return k;
}

// 4 px grid.
namespace sp { constexpr float xs = 4, sm = 8, md = 12, lg = 16, xl = 24, xxl = 32; }
namespace radius { constexpr float sm = 6, md = 10, lg = 14; }

// Typography (px at 96 DPI).
namespace type { constexpr float title = 18, section = 14, body = 13, caption = 11; }

// Motion (seconds).
namespace motion { constexpr float hover = 0.10f, state = 0.16f, popup = 0.18f, window = 0.22f, workspace = 0.26f; }

// CSS-style cubic bezier easing, x1,y1,x2,y2 as in Hyprland's `bezier = ...`.
inline float cubicBezier(float x1, float y1, float x2, float y2, float t) {
    if (t <= 0.f) return 0.f;
    if (t >= 1.f) return 1.f;
    auto bx = [&](float s) { const float u = 1 - s; return 3 * u * u * s * x1 + 3 * u * s * s * x2 + s * s * s; };
    auto by = [&](float s) { const float u = 1 - s; return 3 * u * u * s * y1 + 3 * u * s * s * y2 + s * s * s; };
    auto dx = [&](float s) { const float u = 1 - s; return 3 * u * u * x1 + 6 * u * s * (x2 - x1) + 3 * s * s * (1 - x2); };
    float s = t;
    for (int i = 0; i < 8; ++i) {                // Newton
        const float err = bx(s) - t, d = dx(s);
        if (std::fabs(err) < 1e-5f) return by(s);
        if (std::fabs(d) < 1e-6f) break;
        s -= err / d;
    }
    float lo = 0, hi = 1;                        // bisection fallback
    s = t;
    for (int i = 0; i < 24; ++i) {
        (bx(s) < t ? lo : hi) = s;
        s = (lo + hi) * 0.5f;
    }
    return by(s);
}

inline float easeOutCubic(float t) { return cubicBezier(0.33f, 1.f, 0.68f, 1.f, t); }
inline float easeWindow(float t)   { return cubicBezier(0.05f, 0.9f, 0.1f, 1.05f, t); } // Hyprland-style

} // namespace hw::ui
