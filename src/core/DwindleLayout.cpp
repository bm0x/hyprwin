// Geometry semantics ported from Hyprland's CDwindleAlgorithm
// (https://github.com/hyprwm/Hyprland), BSD-3-Clause,
// Copyright (c) 2022-2026, vaxerski.

#include "DwindleLayout.hpp"

#include <algorithm>

namespace hw::layout {

std::unique_ptr<DwindleLayout::Node> DwindleLayout::makeLeaf(WindowId window) {
    auto node    = std::make_unique<Node>();
    node->window = window;
    return node;
}

DwindleLayout::Node* DwindleLayout::firstLeaf(Node* node) {
    while (node && !node->leaf)
        node = node->first.get();
    return node;
}

DwindleLayout::Node* DwindleLayout::findLeaf(Node* node, WindowId window) {
    if (!node)
        return nullptr;
    if (node->leaf)
        return node->window == window ? node : nullptr;
    if (Node* found = findLeaf(node->first.get(), window))
        return found;
    return findLeaf(node->second.get(), window);
}

void DwindleLayout::insert(WindowId window) {
    if (!m_root) {
        m_root    = makeLeaf(window);
        m_focused = m_root.get();
        return;
    }

    Node* target = m_focused ? m_focused : firstLeaf(m_root.get());

    // The target leaf becomes an internal node: the old window on the first
    // side, the new one on the second side (Hyprland: addTarget).
    const WindowId previous = target->window;
    target->leaf           = false;
    target->window         = 0;
    target->first          = makeLeaf(previous);
    target->second         = makeLeaf(window);
    target->first->parent  = target;
    target->second->parent = target;
    if (target == m_root.get())
        target->ratio = m_rootRatio;
    m_focused              = target->second.get();
}

void DwindleLayout::remove(WindowId window) {
    Node* leaf = findLeaf(m_root.get(), window);
    if (!leaf)
        return;

    const bool removedFocused = m_focused == leaf;

    Node* parent = leaf->parent;
    if (!parent) {
        m_root.reset();
        m_focused = nullptr;
        return;
    }

    Node*                 grand   = parent->parent;
    std::unique_ptr<Node> sibling = parent->first.get() == leaf ? std::move(parent->second) : std::move(parent->first);
    sibling->parent               = grand;

    if (!grand)
        m_root = std::move(sibling);
    else if (grand->first.get() == parent)
        grand->first = std::move(sibling);
    else
        grand->second = std::move(sibling);

    if (removedFocused)
        m_focused = firstLeaf(m_root.get());
}

void DwindleLayout::focus(WindowId window) {
    if (Node* leaf = findLeaf(m_root.get(), window))
        m_focused = leaf;
}

void DwindleLayout::setSplitMultiplier(float multiplier) {
    m_splitMultiplier = multiplier > 0.f ? multiplier : 1.f;
}

void DwindleLayout::setSplitRatio(float fraction) {
    m_rootRatio = std::clamp(fraction * 2.f, 0.4f, 1.6f);
    if (m_root && !m_root->leaf)
        m_root->ratio = m_rootRatio;
}

bool DwindleLayout::empty() const {
    return m_root == nullptr;
}

bool DwindleLayout::contains(WindowId window) const {
    std::vector<const Node*> stack;
    if (m_root)
        stack.push_back(m_root.get());

    while (!stack.empty()) {
        const Node* node = stack.back();
        stack.pop_back();

        if (node->leaf) {
            if (node->window == window)
                return true;
            continue;
        }

        if (node->first)
            stack.push_back(node->first.get());
        if (node->second)
            stack.push_back(node->second.get());
    }

    return false;
}

std::optional<WindowId> DwindleLayout::focused() const {
    if (!m_focused)
        return std::nullopt;
    return m_focused->window;
}

std::vector<WindowId> DwindleLayout::windows() const {
    std::vector<WindowId> result;

    std::vector<const Node*> stack;
    if (m_root)
        stack.push_back(m_root.get());

    while (!stack.empty()) {
        const Node* node = stack.back();
        stack.pop_back();

        if (node->leaf) {
            result.push_back(node->window);
            continue;
        }

        // Push second before first so the first subtree is visited first.
        if (node->second)
            stack.push_back(node->second.get());
        if (node->first)
            stack.push_back(node->first.get());
    }

    return result;
}

std::vector<std::pair<WindowId, Rect>> DwindleLayout::arrange(const Rect& workArea, int gapsIn, int gapsOut) const {
    std::vector<std::pair<WindowId, Rect>> result;
    if (!m_root)
        return result;

    const int halfIn     = gapsIn / 2;
    const int outerInset = std::max(0, gapsOut - halfIn);
    arrangeNode(*m_root, workArea.deflated(outerInset), gapsIn, result);
    return result;
}

void DwindleLayout::arrangeNode(const Node& node, const Rect& box, int gapsIn, std::vector<std::pair<WindowId, Rect>>& out) const {
    if (node.leaf) {
        out.emplace_back(node.window, box.deflated(gapsIn / 2));
        return;
    }

    // Hyprland: splitTop = box.h * split_width_multiplier > box.w
    const bool splitTop = static_cast<float>(box.h) * m_splitMultiplier > static_cast<float>(box.w);

    if (!splitTop) {
        const int first = static_cast<int>(static_cast<float>(box.w) / 2.f * node.ratio);
        arrangeNode(*node.first, Rect{box.x, box.y, first, box.h}, gapsIn, out);
        arrangeNode(*node.second, Rect{box.x + first, box.y, box.w - first, box.h}, gapsIn, out);
    } else {
        const int first = static_cast<int>(static_cast<float>(box.h) / 2.f * node.ratio);
        arrangeNode(*node.first, Rect{box.x, box.y, box.w, first}, gapsIn, out);
        arrangeNode(*node.second, Rect{box.x, box.y + first, box.w, box.h - first}, gapsIn, out);
    }
}

const char* DwindleLayout::name() const {
    return "dwindle";
}

}
