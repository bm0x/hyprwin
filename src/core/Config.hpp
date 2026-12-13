#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace hw {

// Colors are 0xRRGGBB. Every surface of Hyprwin (bar, menus, settings,
// widgets) reads the same theme so the whole desktop can be restyled from
// one file.
struct Theme {
    std::uint32_t bg        = 0x1a1b26;
    std::uint32_t fg        = 0xc0caf5;
    std::uint32_t accent    = 0x7aa2f7;
    std::uint32_t barBg     = 0x16161e;
    std::uint32_t barFg     = 0xa9b1d6;
    std::uint32_t barActive = 0x7aa2f7;
};

struct Config {
    int                      gapsIn         = 8;
    int                      gapsOut        = 16;
    float                    splitMultiplier = 1.f;
    bool                     tiling         = true;
    std::string              layout         = "dwindle";
    int                      masterCount    = 1;
    float                    masterRatio    = 0.6f;
    std::vector<std::string> skipProcesses; // lowercase exe names, e.g. "explorer.exe"
    Theme                    theme;
    bool                     barEnabled = true;
    std::string              barEdge    = "top"; // top | bottom | left | right
    int                      barSize    = 30;    // logical px at 96 DPI
    // Shell surface. Off by default: hiding the taskbar also hides the tray,
    // so it is a deliberate opt-in (see docs/DESIGN.md, "Shell").
    bool                     shellHideTaskbar = false;
    bool                     shellHideDesktop = false;
    bool                     shellShowGuide   = true;
};

// Parses a `category:key = value` configuration file.
// Missing keys keep their defaults; unknown keys are reported on stderr.
Config loadConfig(const std::filesystem::path& path);

// Rewrites the given keys in place, preserving comments, unknown keys and
// key order; keys that are not present yet are appended. Used by the
// settings panel so editing options never destroys a hand-written config.
// Creates the file when it does not exist. Returns false on I/O failure.
bool updateConfigKeys(const std::filesystem::path& path, const std::vector<std::pair<std::string, std::string>>& values);

// "#RRGGBB", "RRGGBB" or "rgb(r, g, b)". Returns the fallback on garbage.
std::uint32_t parseColor(std::string_view text, std::uint32_t fallback);
std::string   formatColor(std::uint32_t color);

}
