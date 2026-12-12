#include "MonocleLayout.hpp"

#include <algorithm>

namespace hw::layout {

void MonocleLayout::insert(WindowId window) {
    m_windows.push_back(window);
    m_focused = window;
}

void MonocleLayout::remove(WindowId window) {
    const auto it = std::find(m_windows.begin(), m_windows.end(), window);
    if (it == m_windows.end())
        return;

    m_windows.erase(it);

    if (m_focused == window)
        m_focused = m_windows.empty() ? std::nullopt : std::optional<WindowId>(m_windows.front());
}

void MonocleLayout::focus(WindowId window) {
    if (contains(window))
        m_focused = window;
}

bool MonocleLayout::empty() const {
    return m_windows.empty();
}

bool MonocleLayout::contains(WindowId window) const {
    return std::find(m_windows.begin(), m_windows.end(), window) != m_windows.end();
}

std::optional<WindowId> MonocleLayout::focused() const {
    return m_focused;
}

std::vector<WindowId> MonocleLayout::windows() const {
    return m_windows;
}

std::vector<std::pair<WindowId, Rect>> MonocleLayout::arrange(const Rect& workArea, int gapsIn, int gapsOut) const {
    std::vector<std::pair<WindowId, Rect>> result;
    if (m_windows.empty())
        return result;

    const int  halfIn     = gapsIn / 2;
    const int  outerInset = std::max(0, gapsOut - halfIn);
    const Rect area       = workArea.deflated(outerInset).deflated(halfIn);

    result.reserve(m_windows.size());
    for (const auto window : m_windows)
        result.emplace_back(window, area);

    return result;
}

const char* MonocleLayout::name() const {
    return "monocle";
}

}
