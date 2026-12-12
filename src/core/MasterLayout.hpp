#pragma once

#include <optional>
#include <vector>

#include "Layout.hpp"

namespace hw::layout {

// Master/stack layout: the first `masterCount` windows sit in a left column,
// the rest are stacked on the right. Inspired by Hyprland's master algorithm.
class MasterLayout : public ILayout {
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

    void setMasterCount(int count);
    void setMasterRatio(float ratio);

  private:
    std::vector<WindowId>     m_windows;
    std::optional<WindowId>   m_focused;
    int                       m_masterCount = 1;
    float                     m_masterRatio = 0.6f;
};

}
