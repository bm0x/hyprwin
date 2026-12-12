#pragma once

#include <optional>
#include <vector>

#include "Layout.hpp"

namespace hw::layout {

// Every window occupies the whole work area; the window manager raises the
// focused one. Useful for presentations or single-window focus.
class MonocleLayout : public ILayout {
  public:
    void insert(WindowId window) override;
    void remove(WindowId window) override;
    void focus(WindowId window) override;

    [[nodiscard]] bool                    empty() const override;
    [[nodiscard]] bool                    contains(WindowId window) const override;
    [[nodiscard]] std::optional<WindowId>  focused() const override;
    [[nodiscard]] std::vector<WindowId>    windows() const override;

    [[nodiscard]] std::vector<std::pair<WindowId, Rect>> arrange(const Rect& workArea, int gapsIn, int gapsOut) const override;

    [[nodiscard]] const char* name() const override;

  private:
    std::vector<WindowId>   m_windows;
    std::optional<WindowId> m_focused;
};

}
