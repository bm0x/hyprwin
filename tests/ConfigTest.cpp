#include "core/Config.hpp"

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

const std::filesystem::path g_root = std::filesystem::temp_directory_path() / "hyprwin-config-tests";

std::filesystem::path writeFile(const std::string& name, const std::string& content) {
    std::filesystem::create_directories(g_root);
    const auto path = g_root / name;
    std::ofstream(path) << content;
    return path;
}

}

int main() {
    // parseColor accepts the three documented spellings.
    expect(hw::parseColor("#7aa2f7", 0) == 0x7aa2f7u, "parseColor #RRGGBB");
    expect(hw::parseColor("c0caf5", 0) == 0xc0caf5u, "parseColor RRGGBB");
    expect(hw::parseColor("rgb(255, 0, 128)", 0) == 0xff0080u, "parseColor rgb()");
    expect(hw::parseColor("rgb(300,0,0)", 0x111111u) == 0x111111u, "parseColor rejects out-of-range rgb");
    expect(hw::parseColor("nonsense", 0x222222u) == 0x222222u, "parseColor falls back on garbage");
    expect(hw::parseColor("", 0x333333u) == 0x333333u, "parseColor falls back on empty");
    expect(hw::formatColor(0x7aa2f7u) == "#7aa2f7", "formatColor roundtrip");
    expect(hw::parseColor(hw::formatColor(0x00ff00u), 0) == 0x00ff00u, "formatColor parses back");

    // Theme keys are read from the config file; a trailing comment must not
    // eat the value and a color must not be mistaken for a comment.
    const auto themed = writeFile("theme.conf", "# a full-line comment\n"
                                               "theme:bg = #101010 # trailing comment\n"
                                               "theme:fg = rgb(1, 2, 3)\n"
                                               "theme:accent = #ff0000\n"
                                               "theme:bar_bg = 202020\n"
                                               "theme:bar_fg = #eeeeee\n"
                                               "theme:bar_active = #00ff00\n");
    const auto config = hw::loadConfig(themed);
    expect(config.theme.bg == 0x101010u, "theme:bg with trailing comment");
    expect(config.theme.bg == 0x101010u, "theme:bg");
    expect(config.theme.fg == 0x010203u, "theme:fg rgb()");
    expect(config.theme.accent == 0xff0000u, "theme:accent");
    expect(config.theme.barBg == 0x202020u, "theme:bar_bg");
    expect(config.theme.barFg == 0xeeeeeeu, "theme:bar_fg");
    expect(config.theme.barActive == 0x00ff00u, "theme:bar_active");

    // Bar geometry keys, including validation of the edge value.
    const auto bar = writeFile("bar.conf", "bar:enabled = false\n"
                                          "bar:edge = bottom\n"
                                          "bar:size = 44\n");
    const auto barConfig = hw::loadConfig(bar);
    expect(!barConfig.barEnabled, "bar:enabled false");
    expect(barConfig.barEdge == "bottom", "bar:edge bottom");
    expect(barConfig.barSize == 44, "bar:size");

    const auto badEdge = writeFile("badedge.conf", "bar:edge = diagonal\n");
    expect(hw::loadConfig(badEdge).barEdge == "top", "bar:edge rejects invalid value");

    const auto clamped = writeFile("clamped.conf", "bar:size = 9999\n");
    expect(hw::loadConfig(clamped).barSize == 128, "bar:size clamps high");

    // Shell surface keys: independent flags, both off unless asked for.
    const auto surface = writeFile("surface.conf", "shell:hide_taskbar = true\n"
                                                   "shell:hide_desktop = yes\n");
    const auto surfaceConfig = hw::loadConfig(surface);
    expect(surfaceConfig.shellHideTaskbar, "shell:hide_taskbar true");
    expect(surfaceConfig.shellHideDesktop, "shell:hide_desktop yes");

    const auto surfaceOff = writeFile("surfaceoff.conf", "shell:hide_taskbar = false\n"
                                                         "shell:hide_desktop = off\n");
    const auto surfaceOffConfig = hw::loadConfig(surfaceOff);
    expect(!surfaceOffConfig.shellHideTaskbar, "shell:hide_taskbar false");
    expect(!surfaceOffConfig.shellHideDesktop, "shell:hide_desktop off");

    // Missing file keeps every default, including the theme.
    const auto missing = hw::loadConfig(g_root / "does-not-exist.conf");
    expect(missing.barEnabled && missing.barEdge == "top" && missing.barSize == 30, "defaults preserved without file");
    expect(!missing.shellHideTaskbar && !missing.shellHideDesktop, "shell surface stays visible by default");
    expect(missing.theme.barBg == 0x16161eu, "default theme preserved without file");

    // updateConfigKeys rewrites only what it is asked to change.
    const auto edited = writeFile("update.conf", "# keep me\n"
                                                 "general:gaps_in = 8\n"
                                                 "custom:key = untouched\n"
                                                 "theme:bg = #101010 # note\n");
    expect(hw::updateConfigKeys(edited, {{"general:gaps_in", "24"}, {"bar:edge", "right"}}), "updateConfigKeys succeeds");

    const auto updated = hw::loadConfig(edited);
    expect(updated.gapsIn == 24, "updateConfigKeys replaces an existing key");
    expect(updated.barEdge == "right", "updateConfigKeys appends a missing key");

    std::ifstream editedFile(edited);
    std::string   editedText((std::istreambuf_iterator<char>(editedFile)), std::istreambuf_iterator<char>());
    editedFile.close();
    expect(editedText.find("# keep me") != std::string::npos, "updateConfigKeys preserves comments");
    expect(editedText.find("custom:key = untouched") != std::string::npos, "updateConfigKeys preserves unknown keys");

    // Writing to a file that does not exist yet bootstraps it.
    const auto fresh = g_root / "fresh.conf";
    std::filesystem::remove(fresh);
    expect(hw::updateConfigKeys(fresh, {{"general:gaps_out", "12"}}), "updateConfigKeys creates the file");
    expect(hw::loadConfig(fresh).gapsOut == 12, "created file parses");

    std::filesystem::remove_all(g_root);

    if (g_failures > 0) {
        std::fprintf(stderr, "%d test(s) failed\n", g_failures);
        return 1;
    }
    std::printf("all config tests passed\n");
    return 0;
}
