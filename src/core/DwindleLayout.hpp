#pragma once

#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "Layout.hpp"

namespace hw::layout {

// Binary-tree tiling layout. The geometry semantics are a port of Hyprland's
// CDwindleAlgorithm (BSD-3-Clause, Copyright (c) 2022-2026, vaxerski): every
// internal node splits its box in two halves, either left/right or top/bottom,
// chosen from the box aspect ratio.
class DwindleLayout : public ILayout {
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

    void setSplitMultiplier(float multiplier);
    void setSplitRatio(float fraction);

  private:
    struct Node {
        bool                  leaf   = true;
        WindowId              window = 0;
        std::unique_ptr<Node> first;
        std::unique_ptr<Node> second;
        Node*                 parent = nullptr;
        float                 ratio  = 1.f;
    };

    static std::unique_ptr<Node> makeLeaf(WindowId window);
    static Node*                 firstLeaf(Node* node);
    static Node*                 findLeaf(Node* node, WindowId window);

    void arrangeNode(const Node& node, const Rect& box, int gapsIn, std::vector<std::pair<WindowId, Rect>>& out) const;

    std::unique_ptr<Node> m_root;
    Node*                 m_focused         = nullptr;
    float                 m_splitMultiplier = 1.f;
    float                 m_rootRatio       = 1.f;
};

}
