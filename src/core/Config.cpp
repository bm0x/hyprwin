#include "Config.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

namespace {

std::string trim(const std::string& text) {
    const auto isSpace = [](unsigned char character) { return std::isspace(character) != 0; };
    const auto begin   = std::find_if_not(text.begin(), text.end(), isSpace);
    const auto end     = std::find_if_not(text.rbegin(), text.rend(), isSpace).base();
    if (begin >= end)
        return {};
    return std::string(begin, end);
}

bool parseBool(const std::string& value) {
    return value == "true" || value == "1" || value == "yes" || value == "on";
}

// A '#' starts a comment unless it introduces a color literal: `#101010`
// must survive comment stripping.
bool looksLikeColor(const std::string& line, std::size_t hash) {
    if (hash + 6 >= line.size())
        return false;

    for (std::size_t i = hash + 1; i <= hash + 6; ++i) {
        if (std::isxdigit(static_cast<unsigned char>(line[i])) == 0)
            return false;
    }

    // Refuse longer hex runs so a word like "#deadbeef" is not mistaken for
    // a color and left in the value.
    return std::isalnum(static_cast<unsigned char>(line[hash + 7])) == 0 && line[hash + 7] != '#';
}

std::string toLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return text;
}

int hexDigit(char character) {
    if (character >= '0' && character <= '9')
        return character - '0';
    if (character >= 'a' && character <= 'f')
        return character - 'a' + 10;
    if (character >= 'A' && character <= 'F')
        return character - 'A' + 10;
    return -1;
}

std::vector<std::string> parseList(const std::string& value) {
    std::vector<std::string> items;
    std::string              current;
    for (const char character : value) {
        if (character == ',') {
            if (!current.empty())
                items.push_back(current);
            current.clear();
        } else if (!std::isspace(static_cast<unsigned char>(character)))
            current += character;
    }
    if (!current.empty())
        items.push_back(current);
    return items;
}

}

namespace hw {

Config loadConfig(const std::filesystem::path& path) {
    Config config;

    std::ifstream file(path);
    if (!file) {
        std::fprintf(stderr, "[hyprwin] no config at %s, using defaults\n", path.string().c_str());
        return config;
    }

    std::string line;
    int         lineNumber = 0;
    while (std::getline(file, line)) {
        ++lineNumber;

        // Strip comments, but keep color literals like `#101010` intact.
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] != '#' || looksLikeColor(line, i))
                continue;
            line.erase(i);
            break;
        }

        line = trim(line);
        if (line.empty())
            continue;

        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            std::fprintf(stderr, "[hyprwin] %s:%d: expected key = value\n", path.string().c_str(), lineNumber);
            continue;
        }

        const std::string key   = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));

        if (key == "general:gaps") {
            // Legacy single-gap key: sets both inner and outer gaps.
            config.gapsIn  = std::max(0, std::atoi(value.c_str()));
            config.gapsOut = std::max(0, std::atoi(value.c_str()));
        } else if (key == "general:gaps_in")
            config.gapsIn = std::max(0, std::atoi(value.c_str()));
        else if (key == "general:gaps_out")
            config.gapsOut = std::max(0, std::atoi(value.c_str()));
        else if (key == "general:tiling")
            config.tiling = parseBool(value);
        else if (key == "general:layout")
            config.layout = toLower(value);
        else if (key == "dwindle:split_width_multiplier")
            config.splitMultiplier = std::strtof(value.c_str(), nullptr);
        else if (key == "master:mfact")
            config.masterRatio = std::strtof(value.c_str(), nullptr);
        else if (key == "master:mcount")
            config.masterCount = std::max(1, std::atoi(value.c_str()));
        else if (key == "windowrule:skip")
            config.skipProcesses = parseList(toLower(value));
        else if (key == "theme:bg")
            config.theme.bg = parseColor(value, config.theme.bg);
        else if (key == "theme:fg")
            config.theme.fg = parseColor(value, config.theme.fg);
        else if (key == "theme:accent")
            config.theme.accent = parseColor(value, config.theme.accent);
        else if (key == "theme:bar_bg")
            config.theme.barBg = parseColor(value, config.theme.barBg);
        else if (key == "theme:bar_fg")
            config.theme.barFg = parseColor(value, config.theme.barFg);
        else if (key == "theme:bar_active")
            config.theme.barActive = parseColor(value, config.theme.barActive);
        else if (key == "bar:enabled")
            config.barEnabled = parseBool(value);
        else if (key == "bar:edge") {
            const std::string edge = toLower(value);
            if (edge == "top" || edge == "bottom" || edge == "left" || edge == "right")
                config.barEdge = edge;
            else
                std::fprintf(stderr, "[hyprwin] %s:%d: invalid bar edge '%s' (top|bottom|left|right)\n", path.string().c_str(), lineNumber,
                             value.c_str());
        } else if (key == "bar:size")
            config.barSize = std::clamp(std::atoi(value.c_str()), 8, 128);
        else if (key == "shell:hide_taskbar")
            config.shellHideTaskbar = parseBool(value);
        else if (key == "shell:hide_desktop")
            config.shellHideDesktop = parseBool(value);
        else if (key == "shell:show_guide")
            config.shellShowGuide = parseBool(value);
        else
            std::fprintf(stderr, "[hyprwin] %s:%d: unknown key '%s'\n", path.string().c_str(), lineNumber, key.c_str());
    }

    return config;
}

std::uint32_t parseColor(std::string_view text, std::uint32_t fallback) {
    while (!text.empty() && (text.front() == '#' || std::isspace(static_cast<unsigned char>(text.front()))))
        text.remove_prefix(1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.remove_suffix(1);

    // rgb(r, g, b)
    if (text.size() > 4 && text.substr(0, 4) == "rgb(" && text.back() == ')') {
        const std::string body(text.substr(4, text.size() - 5));
        int                values[3] = {};
        int                count     = 0;
        char*              end       = nullptr;
        const char*        cursor    = body.c_str();
        while (count < 3) {
            values[count] = static_cast<int>(std::strtol(cursor, &end, 10));
            if (end == cursor)
                return fallback;
            cursor = end;
            ++count;
            if (count < 3) {
                while (*cursor == ' ' || *cursor == ',')
                    ++cursor;
            }
        }
        for (const int value : values) {
            if (value < 0 || value > 255)
                return fallback;
        }
        return (static_cast<std::uint32_t>(values[0]) << 16) | (static_cast<std::uint32_t>(values[1]) << 8) | static_cast<std::uint32_t>(values[2]);
    }

    if (text.size() != 6)
        return fallback;

    std::uint32_t color = 0;
    for (const char character : text) {
        const int digit = hexDigit(character);
        if (digit < 0)
            return fallback;
        color = (color << 4) | static_cast<std::uint32_t>(digit);
    }
    return color;
}

std::string formatColor(std::uint32_t color) {
    char buffer[8];
    std::snprintf(buffer, sizeof(buffer), "#%06x", color & 0xFFFFFF);
    return buffer;
}

bool updateConfigKeys(const std::filesystem::path& path, const std::vector<std::pair<std::string, std::string>>& values) {
    std::vector<std::string> lines;

    std::ifstream file(path);
    std::string   line;
    while (std::getline(file, line))
        lines.push_back(line);
    file.close();

    for (const auto& [key, value] : values) {
        bool replaced = false;

        for (auto& existing : lines) {
            if (existing.find_first_not_of(" \t") == std::string::npos || existing[existing.find_first_not_of(" \t")] == '#')
                continue;

            const auto equals = existing.find('=');
            if (equals == std::string::npos || trim(existing.substr(0, equals)) != key)
                continue;

            existing     = key + " = " + value;
            replaced     = true;
            break;
        }

        if (replaced)
            continue;

        // Append under a blank line so the file stays readable.
        if (!lines.empty()) {
            const auto last = std::find_if(lines.rbegin(), lines.rend(), [](const std::string& text) { return !trim(text).empty(); });
            if (last != lines.rend())
                lines.push_back(std::string());
        }
        lines.push_back(key + " = " + value);
    }

    std::ofstream output(path, std::ios::trunc);
    if (!output)
        return false;

    for (const auto& text : lines)
        output << text << '\n';

    return static_cast<bool>(output);
}

}
