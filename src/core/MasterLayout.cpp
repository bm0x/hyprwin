#include "MasterLayout.hpp"

#include <algorithm>

namespace hw::layout {

void MasterLayout::insert(WindowId window) {
    m_windows.push_back(window);
    m_focused = window;
}

void MasterLayout::remove(WindowId window) {
    const auto it = std::find(m_windows.begin(), m_windows.end(), window);
    if (it == m_windows.end())
        return;

    m_windows.erase(it);

    if (m_focused == window)
        m_focused = m_windows.empty() ? std::nullopt : std::optional<WindowId>(m_windows.front());
}

void MasterLayout::focus(WindowId window) {
    if (contains(window))
        m_focused = window;
}

bool MasterLayout::empty() const {
    return m_windows.empty();
}

bool MasterLayout::contains(WindowId window) const {
    return std::find(m_windows.begin(), m_windows.end(), window) != m_windows.end();
}

std::optional<WindowId> MasterLayout::focused() const {
    return m_focused;
}

std::vector<WindowId> MasterLayout::windows() const {
    return m_windows;
}

std::vector<std::pair<WindowId, Rect>> MasterLayout::arrange(const Rect& workArea, int gapsIn, int gapsOut) const {
    std::vector<std::pair<WindowId, Rect>> result;
    if (m_windows.empty())
        return result;

    const int  halfIn     = gapsIn / 2;
    const int  outerInset = std::max(0, gapsOut - halfIn);
    const Rect area       = workArea.deflated(outerInset);

    if (m_windows.size() == 1) {
        result.emplace_back(m_windows.front(), area.deflated(halfIn));
        return result;
    }

    const int masters    = std::clamp(m_masterCount, 1, static_cast<int>(m_windows.size()));
    const int stackCount = static_cast<int>(m_windows.size()) - masters;

    const int masterWidth = static_cast<int>(static_cast<float>(area.w) * m_masterRatio);

    for (int i = 0; i < masters; ++i) {
        const int height = area.h / masters;
        const int y      = area.y + height * i;
        result.emplace_back(m_windows[i], Rect{area.x, y, masterWidth, i == masters - 1 ? area.h - height * i : height}.deflated(halfIn));
    }

    const int stackX = area.x + masterWidth;
    for (int i = 0; i < stackCount; ++i) {
        const int height = area.h / stackCount;
        const int y      = area.y + height * i;
        result.emplace_back(m_windows[masters + i],
                            Rect{stackX, y, area.w - masterWidth, i == stackCount - 1 ? area.h - height * i : height}.deflated(halfIn));
    }

    return result;
}

void MasterLayout::setMasterCount(int count) {
    m_masterCount = count > 0 ? count : 1;
}

void MasterLayout::setMasterRatio(float ratio) {
    m_masterRatio = std::clamp(ratio, 0.1f, 0.9f);
}

const char* MasterLayout::name() const {
    return "master";
}

}
