#include "core/Config.hpp"
#include "core/DwindleLayout.hpp"
#include "core/Layout.hpp"
#include "core/MasterLayout.hpp"
#include "core/MonocleLayout.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    } else
        std::printf("ok: %s\n", what);
}

void expectEqual(int actual, int expected, const char* what) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL: %s (expected %d, got %d)\n", what, expected, actual);
        ++g_failures;
    } else
        std::printf("ok: %s\n", what);
}

void testDwindle() {
    using hw::layout::DwindleLayout;
    using hw::layout::Rect;

    {
        DwindleLayout layout;
        layout.insert(1);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 1, "dwindle: single window is arranged");
        expectEqual(boxes.at(0).second.w, 1920, "dwindle: single window width");
        expectEqual(boxes.at(0).second.h, 1080, "dwindle: single window height");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 2, "dwindle: two windows are arranged");
        // Wide area -> left/right split; ratio 1.0 -> two 960px columns.
        expectEqual(boxes.at(0).second.w, 960, "dwindle: first window is half width");
        expectEqual(boxes.at(1).second.x, 960, "dwindle: second window starts at the middle");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 3, "dwindle: three windows are arranged");

        bool foundThird = false;
        for (const auto& [id, rect] : boxes) {
            if (id == 3) {
                foundThird = true;
                // 960x1080 column -> top/bottom split -> 540px tall.
                expectEqual(rect.h, 540, "dwindle: third window is half height of its column");
            }
        }
        expect(foundThird, "dwindle: third window is present");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        const auto boxes = layout.arrange(Rect{0, 0, 1000, 1000}, 10, 10);
        // Outer inset 5 + leaf inset 5 = 10; between windows 5 + 5 = 10.
        expectEqual(boxes.at(0).second.x, 10, "dwindle: outer gap applied");
        expectEqual(boxes.at(0).second.y, 10, "dwindle: outer gap applied vertically");
        expectEqual(boxes.at(1).second.x - boxes.at(0).second.right(), 10, "dwindle: inner gap applied between windows");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        layout.remove(2);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 2, "dwindle: removing a window leaves two");
        expect(layout.contains(1) && layout.contains(3) && !layout.contains(2), "dwindle: removed window is gone");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.focus(1);
        layout.insert(3);
        expect(layout.focused().has_value() && *layout.focused() == 3, "dwindle: new window becomes focused");
        expect(layout.contains(1) && layout.contains(2) && layout.contains(3), "dwindle: all windows tracked");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.remove(1);
        expect(layout.empty(), "dwindle: removing the only window empties the layout");
        expect(!layout.focused().has_value(), "dwindle: no focus when empty");
    }

    {
        DwindleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        layout.remove(3);
        expect(layout.focused().has_value(), "dwindle: focus falls back after removing the focused window");
        expect(layout.contains(1) && layout.contains(2), "dwindle: remaining windows survive");
    }
}

void testMaster() {
    using hw::layout::MasterLayout;
    using hw::layout::Rect;

    {
        MasterLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 3, "master: three windows are arranged");

        for (const auto& [id, rect] : boxes) {
            if (id == 1) {
                expectEqual(rect.w, 1152, "master: master column is 60% wide");
                expectEqual(rect.h, 1080, "master: master window is full height");
            } else if (id == 2) {
                expectEqual(rect.x, 1152, "master: stack starts after the master column");
                expectEqual(rect.h, 540, "master: first stack window is half height");
            } else if (id == 3)
                expectEqual(rect.h, 540, "master: second stack window is half height");
        }
    }

    {
        MasterLayout layout;
        layout.insert(1);
        layout.insert(2);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 10, 16);
        int        masterRight = 0;
        int        stackLeft   = 0;
        for (const auto& [id, rect] : boxes) {
            if (id == 1) {
                expectEqual(rect.x, 16, "master: outer gap equals gaps_out");
                masterRight = rect.x + rect.w;
            } else
                stackLeft = rect.x;
        }
        expectEqual(stackLeft - masterRight, 10, "master: inner gap equals gaps_in");
    }

    {
        MasterLayout layout;
        layout.setMasterCount(2);
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        for (const auto& [id, rect] : boxes) {
            if (id == 1)
                expectEqual(rect.h, 540, "master: two masters split the column height");
            if (id == 3)
                expectEqual(rect.h, 1080, "master: single stack window is full height");
        }
    }

    {
        MasterLayout layout;
        layout.insert(1);
        layout.remove(1);
        expect(layout.empty(), "master: empty after removing the only window");
    }

    {
        MasterLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.focus(1);
        expect(layout.focused().has_value() && *layout.focused() == 1, "master: focus is tracked");
        layout.remove(1);
        expect(layout.focused().has_value() && *layout.focused() == 2, "master: focus falls back to a remaining window");
    }
}

void testMonocle() {
    using hw::layout::MonocleLayout;
    using hw::layout::Rect;

    {
        MonocleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.insert(3);
        const auto boxes = layout.arrange(Rect{0, 0, 1920, 1080}, 0, 0);
        expect(boxes.size() == 3, "monocle: all windows are arranged");

        bool allSame = true;
        for (const auto& [id, rect] : boxes)
            allSame = allSame && rect.x == 0 && rect.y == 0 && rect.w == 1920 && rect.h == 1080;
        expect(allSame, "monocle: every window fills the work area");
    }

    {
        MonocleLayout layout;
        layout.insert(1);
        layout.insert(2);
        const auto boxes = layout.arrange(Rect{0, 0, 1000, 1000}, 10, 20);
        expectEqual(boxes.at(0).second.x, 20, "monocle: outer gap equals gaps_out");
    }

    {
        MonocleLayout layout;
        layout.insert(1);
        layout.insert(2);
        layout.focus(1);
        expect(layout.focused().has_value() && *layout.focused() == 1, "monocle: focus is tracked");
        layout.remove(1);
        expect(layout.focused().has_value() && *layout.focused() == 2, "monocle: focus falls back to a remaining window");
    }
}

void testConfig() {
    const auto path = std::filesystem::temp_directory_path() / "hyprwin-config-test.conf";
    {
        std::ofstream stream(path);
        stream << "# comment\n"
                  "general:gaps_in = 4\n"
                  "general:gaps_out = 12\n"
                  "general:tiling = false\n"
                  "general:layout = master\n"
                  "dwindle:split_width_multiplier = 1.5\n"
                  "master:mfact = 0.7\n"
                  "master:mcount = 2\n"
                  "windowrule:skip = Explorer.exe, game.exe\n"
                  "unknown:key = 1\n";
    }

    const auto config = hw::loadConfig(path);
    expectEqual(config.gapsIn, 4, "config: gaps_in parsed");
    expectEqual(config.gapsOut, 12, "config: gaps_out parsed");
    expect(!config.tiling, "config: tiling parsed");
    expect(config.layout == "master", "config: layout parsed");
    expect(config.splitMultiplier == 1.5f, "config: split multiplier parsed");
    expect(config.masterRatio == 0.7f, "config: master ratio parsed");
    expectEqual(config.masterCount, 2, "config: master count parsed");
    expect(config.skipProcesses.size() == 2, "config: skip list parsed");
    expect(!config.skipProcesses.empty() && config.skipProcesses[0] == "explorer.exe", "config: skip list is lowercased");

    std::filesystem::remove(path);
}

void testFactory() {
    {
        const auto layout = hw::layout::makeLayout("master");
        expect(std::string(layout->name()) == "master", "factory: master by name");
    }
    {
        const auto layout = hw::layout::makeLayout("monocle");
        expect(std::string(layout->name()) == "monocle", "factory: monocle by name");
    }
    {
        const auto layout = hw::layout::makeLayout("nonsense");
        expect(std::string(layout->name()) == "dwindle", "factory: unknown layout falls back to dwindle");
    }
}

}

int main() {
    testDwindle();
    testMaster();
    testMonocle();
    testConfig();
    testFactory();

    if (g_failures == 0) {
        std::printf("all layout tests passed\n");
        return 0;
    }

    std::fprintf(stderr, "%d layout test(s) failed\n", g_failures);
    return 1;
}
