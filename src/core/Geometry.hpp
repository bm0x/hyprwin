#pragma once

namespace hw::layout {

// Plain integer geometry, independent from any windowing system.
struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    [[nodiscard]] int right() const {
        return x + w;
    }

    [[nodiscard]] int bottom() const {
        return y + h;
    }

    // Shrinks the rectangle by `amount` on every side, clamping to zero.
    [[nodiscard]] Rect deflated(int amount) const {
        const int width  = w - 2 * amount;
        const int height = h - 2 * amount;
        return Rect{x + amount, y + amount, width > 0 ? width : 0, height > 0 ? height : 0};
    }
};

}
