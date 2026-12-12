#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Geometry.hpp"

namespace hw::layout {

using WindowId = std::uintmax_t;

// Common contract for tiling layouts. Implementations are pure geometry and
// know nothing about the windowing system.
class ILayout {
  public:
    virtual ~ILayout() = default;

    virtual void insert(WindowId window) = 0;
    virtual void remove(WindowId window) = 0;
    virtual void focus(WindowId window)  = 0;

    [[nodiscard]] virtual bool                    empty() const              = 0;
    [[nodiscard]] virtual bool                    contains(WindowId window) const = 0;
    [[nodiscard]] virtual std::optional<WindowId> focused() const            = 0;
    [[nodiscard]] virtual std::vector<WindowId>   windows() const            = 0;

    // `gapsIn` separates windows from each other; `gapsOut` is the outer margin.
    [[nodiscard]] virtual std::vector<std::pair<WindowId, Rect>> arrange(const Rect& workArea, int gapsIn, int gapsOut) const = 0;

    [[nodiscard]] virtual const char* name() const = 0;
};

// Creates a layout by name: "dwindle" or "master". Unknown names fall back to
// dwindle.
std::unique_ptr<ILayout> makeLayout(const std::string& name);

}
