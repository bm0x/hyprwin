// Shared Direct2D Settings panel used identically by both hyprwin-settings.exe
// and hyprshell.exe (SETTINGS tab) so both surfaces have 100% design congruence.
#pragma once

#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "core/Config.hpp"
#include "ipc/IpcClient.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class SettingsPanel {
public:
    struct State {
        bool online = false, tiling = true, barEnabled = true;
        int  layout = 0, workspace = 1, gapsIn = 8, gapsOut = 16, mcount = 1, mfact = 60, barEdge = 0, barSize = 30;
    };

    State        s;
    hw::Config   config;
    std::wstring status;
    std::function<void(const hw::Config&)> onConfigChanged;

    void load(bool queryIpc = true) {
        config = hw::loadConfig(L"hyprwin.conf");
        if (queryIpc)
            refreshFromCore();
        else
            syncFromConfig();
    }

    void refreshFromCore() {
        std::vector<std::pair<std::string, std::string>> options;
        s.online = parseOptionLines(hw::ipc::send("getoption"), options);
        for (const auto& [k, v] : options) {
            if (k == "general:tiling") s.tiling = v == "true";
            else if (k == "general:gaps_in") s.gapsIn = std::atoi(v.c_str());
            else if (k == "general:gaps_out") s.gapsOut = std::atoi(v.c_str());
            else if (k == "general:workspace") s.workspace = std::atoi(v.c_str());
            else if (k == "general:layout") s.layout = v == "master" ? 1 : v == "monocle" ? 2 : 0;
            else if (k == "master:mfact") s.mfact = int(std::lround(std::clamp(std::strtof(v.c_str(), nullptr), 0.1f, 0.9f) * 100.f));
            else if (k == "master:mcount") s.mcount = std::atoi(v.c_str());
        }
        syncFromConfig();
    }

    void syncFromConfig() {
        s.barEnabled = config.barEnabled;
        s.barEdge    = config.barEdge == "bottom" ? 1 : config.barEdge == "left" ? 2 : config.barEdge == "right" ? 3 : 0;
        s.barSize    = config.barSize;
    }

    // Draws the 4-card Settings grid (General, Layout preview, Bar, Theme) inside `area`.
    void draw(Gui& g, HWND owner, Rect area, int idBase = 5000) {
        const float gap  = sp::lg;
        const float colW = (area.w - gap) / 2.f;
        const float x1   = area.x;
        const float x2   = area.x + colW + gap;
        const float yTop = area.y;
        const float topH = std::min(262.f, std::max(216.f, (area.h - gap) * 0.56f));
        const float botH = std::max(186.f, area.h - topH - gap);
        const float yBot = yTop + topH + gap;
        const float rowH = 32.f;

        // Card 1: General
        {
            Rect  c = g.card({x1, yTop, colW, topH}, L"General");
            float y = c.y;
            if (g.toggle(idBase + 10, {c.x, y, c.w, rowH}, L"Tiling enabled", s.tiling))
                setOption("general:tiling", s.tiling ? "true" : "false");
            y += rowH + 4;
            g.text({c.x, y, c.w, 18}, L"Layout", g.tk.fgSecondary, type::caption);
            y += 20;
            if (g.segmented(idBase + 20, {c.x, y, c.w, 30}, {L"dwindle", L"master", L"monocle"}, s.layout)) {
                static constexpr const char* kLayouts[] = {"dwindle", "master", "monocle"};
                setOption("general:layout", kLayouts[s.layout]);
            }
            y += 38;
            if (g.stepper(idBase + 30, {c.x, y, c.w, rowH}, L"Inner gaps", s.gapsIn, 0, 64, 2))
                setOption("general:gaps_in", std::to_string(s.gapsIn));
            y += rowH;
            if (g.stepper(idBase + 40, {c.x, y, c.w, rowH}, L"Outer gaps", s.gapsOut, 0, 128, 2))
                setOption("general:gaps_out", std::to_string(s.gapsOut));
        }

        // Card 2: Layout preview + Master
        {
            Rect        c       = g.card({x2, yTop, colW, topH}, L"Layout preview");
            const float prevH   = std::max(72.f, c.h - 96.f);
            drawPreview(g, {c.x, c.y, c.w, prevH});
            const float y = c.y + prevH + 10;
            float       f = static_cast<float>(s.mfact);
            g.text({c.x, y, c.w - 60, 20}, L"Master ratio", g.tk.fgPrimary);
            g.text({c.x, y, c.w, 20}, std::to_wstring(s.mfact) + L"%", g.tk.fgSecondary, type::body, true, 2);
            if (g.slider(idBase + 50, {c.x, y + 22, c.w, 20}, f, 10.f, 90.f)) {
                s.mfact = static_cast<int>(std::lround(f));
                char b[16];
                std::snprintf(b, sizeof(b), "%.2f", s.mfact / 100.0);
                setOption("master:mfact", b);
            }
            if (g.stepper(idBase + 60, {c.x, y + 46, c.w, rowH}, L"Master count", s.mcount, 1, 8))
                setOption("master:mcount", std::to_string(s.mcount));
        }

        // Card 3: Bar
        {
            Rect  c = g.card({x1, yBot, colW, botH}, L"Bar");
            float y = c.y;
            if (g.toggle(idBase + 70, {c.x, y, c.w, rowH}, L"Show bar", s.barEnabled))
                applyBar();
            y += rowH + 4;
            g.text({c.x, y, c.w, 18}, L"Edge", g.tk.fgSecondary, type::caption);
            y += 20;
            if (g.segmented(idBase + 80, {c.x, y, c.w, 30}, {L"top", L"bottom", L"left", L"right"}, s.barEdge))
                applyBar();
            y += 38;
            if (g.stepper(idBase + 90, {c.x, y, c.w, rowH}, L"Size", s.barSize, 8, 128, 2))
                applyBar();
        }

        // Card 4: Theme (6 color swatches + 1-click official presets)
        {
            Rect c = g.card({x2, yBot, colW, botH}, L"Theme");
            struct Sw { const wchar_t* l; const char* k; std::uint32_t v; };
            const Sw sw[] = {{L"Background", "theme:bg", config.theme.bg},
                             {L"Foreground", "theme:fg", config.theme.fg},
                             {L"Accent", "theme:accent", config.theme.accent},
                             {L"Bar bg", "theme:bar_bg", config.theme.barBg},
                             {L"Bar fg", "theme:bar_fg", config.theme.barFg},
                             {L"Bar active", "theme:bar_active", config.theme.barActive}};
            const float cw = (c.w - 8.f) / 2.f;
            const float sh = std::min(30.f, std::max(24.f, (c.h - 46.f) / 3.f));
            for (int i = 0; i < 6; ++i) {
                Rect r{c.x + (i % 2) * (cw + 8.f), c.y + (i / 2) * (sh + 5.f), cw, sh};
                if (g.swatch(idBase + 100 + i * 2, r, sw[i].l, sw[i].v))
                    chooseColor(owner, sw[i].k, sw[i].v, g);
            }

            // Official theme presets row
            struct Preset { const wchar_t* label; hw::Theme th; };
            static constexpr Preset kPresets[] = {
                {L"Tokyo",   {0x1a1b26, 0xc0caf5, 0x7aa2f7, 0x16161e, 0xa9b1d6, 0x7aa2f7}},
                {L"Catpp",   {0x1e1e2e, 0xcdd6f4, 0x89b4fa, 0x181825, 0xbac2de, 0x89b4fa}},
                {L"Gruvbox", {0x282828, 0xebdbb2, 0x83a598, 0x1d2021, 0xa89984, 0x83a598}},
                {L"Dracula", {0x282a36, 0xf8f8f2, 0xbd93f9, 0x21222c, 0xf8f8f2, 0xbd93f9}},
                {L"Nord",    {0x2e3440, 0xeceff4, 0x88c0d0, 0x242933, 0xd8dee9, 0x88c0d0}},
                {L"Forest",  {0x2d353b, 0xd3c6aa, 0xa7c080, 0x232a2e, 0x9da9a0, 0xa7c080}},
            };
            const float py = c.y + 3 * (sh + 5.f) + 6.f;
            const float pw = (c.w - 5 * 4.f) / 6.f;
            const float ph = std::min(26.f, std::max(22.f, c.y + c.h - py));
            for (int i = 0; i < 6; ++i) {
                const bool active = config.theme.bg == kPresets[i].th.bg && config.theme.accent == kPresets[i].th.accent;
                Rect pr{c.x + i * (pw + 4.f), py, pw, ph};
                if (g.button(idBase + 140 + i, pr, kPresets[i].label, active)) {
                    const auto& th = kPresets[i].th;
                    setFileOptions({{"theme:bg", hw::formatColor(th.bg)},
                                    {"theme:fg", hw::formatColor(th.fg)},
                                    {"theme:accent", hw::formatColor(th.accent)},
                                    {"theme:bar_bg", hw::formatColor(th.barBg)},
                                    {"theme:bar_fg", hw::formatColor(th.barFg)},
                                    {"theme:bar_active", hw::formatColor(th.barActive)}});
                    g.tk = tokensFromTheme(config.theme);
                }
            }
        }
    }

    void openConfigFile() {
        wchar_t module[MAX_PATH]{};
        GetModuleFileNameW(nullptr, module, MAX_PATH);
        std::wstring path(module);
        if (const auto slash = path.find_last_of(L"\\/"); slash != std::wstring::npos)
            path.resize(slash + 1);
        path += L"hyprwin.conf";
        if (!std::filesystem::exists(path)) {
            hw::updateConfigKeys(path, {});
            status = L"Created hyprwin.conf next to this executable";
        }
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

private:
    static std::wstring widen(const std::string& t) { return std::wstring(t.begin(), t.end()); }

    static bool parseOptionLines(const std::string& response, std::vector<std::pair<std::string, std::string>>& out) {
        if (response.empty())
            return false;
        std::size_t start = 0;
        while (start < response.size()) {
            const auto        end  = response.find('\n', start);
            const std::string line = response.substr(start, end == std::string::npos ? std::string::npos : end - start);
            start                  = end == std::string::npos ? response.size() : end + 1;
            const auto eq          = line.find(" = ");
            if (eq != std::string::npos)
                out.emplace_back(line.substr(0, eq), line.substr(eq + 3));
        }
        return true;
    }

    void setOption(const std::string& key, const std::string& value) {
        const std::string r = hw::ipc::send("setoption " + key + " " + value);
        if (r == "ok") status = L"Applied " + widen(key);
        else if (r.empty()) status = L"Hyprwin is not running";
        else status = L"Rejected: " + widen(r);
    }

    void setFileOptions(const std::vector<std::pair<std::string, std::string>>& v) {
        if (hw::updateConfigKeys(L"hyprwin.conf", v)) {
            config = hw::loadConfig(L"hyprwin.conf");
            syncFromConfig();
            status = L"Saved to hyprwin.conf \u2014 the core reloads it automatically";
            if (onConfigChanged)
                onConfigChanged(config);
        } else {
            status = L"Could not write hyprwin.conf";
        }
    }

    void applyBar() {
        static constexpr const char* kEdges[] = {"top", "bottom", "left", "right"};
        setFileOptions({{"bar:enabled", s.barEnabled ? "true" : "false"},
                        {"bar:edge", kEdges[std::clamp(s.barEdge, 0, 3)]},
                        {"bar:size", std::to_string(std::clamp(s.barSize, 8, 128))}});
    }

    void chooseColor(HWND owner, const char* key, std::uint32_t current, Gui& g) {
        COLORREF     custom[16] = {};
        CHOOSECOLORW c{};
        c.lStructSize  = sizeof(c);
        c.hwndOwner    = owner;
        c.rgbResult    = RGB((current >> 16) & 0xFF, (current >> 8) & 0xFF, current & 0xFF);
        c.lpCustColors = custom;
        c.Flags        = CC_FULLOPEN | CC_RGBINIT;
        if (!ChooseColorW(&c))
            return;
        const std::uint32_t v = (static_cast<std::uint32_t>(GetRValue(c.rgbResult)) << 16) |
                                (static_cast<std::uint32_t>(GetGValue(c.rgbResult)) << 8) | GetBValue(c.rgbResult);
        setFileOptions({{key, hw::formatColor(v)}});
        g.tk = tokensFromTheme(config.theme);
    }

    void drawPreview(Gui& g, Rect r) const {
        g.fill(r, g.tk.bgBase, radius::sm);
        g.stroke(r, g.tk.borderSubtle, radius::sm);
        const float gap = std::max(2.f, s.gapsIn / 3.f);
        const float out = std::max(4.f, s.gapsOut / 2.f);
        Rect        a{r.x + out, r.y + out, r.w - 2 * out, r.h - 2 * out};
        auto        win = [&](Rect w, bool focus) { g.fill(w, withAlpha(g.tk.accent, focus ? 0.9f : 0.28f), 4); };
        if (!s.tiling) {
            win({a.x + 10, a.y + 8, a.w * .5f, a.h * .5f}, false);
            win({a.x + a.w * .3f, a.y + a.h * .3f, a.w * .5f, a.h * .55f}, true);
            return;
        }
        if (s.layout == 2) {
            win(a, true);
            return;
        }
        if (s.layout == 1) {
            const float mw = a.w * s.mfact / 100.f;
            win({a.x, a.y, mw - gap / 2, a.h}, true);
            win({a.x + mw + gap / 2, a.y, a.w - mw - gap / 2, a.h / 2 - gap / 2}, false);
            win({a.x + mw + gap / 2, a.y + a.h / 2 + gap / 2, a.w - mw - gap / 2, a.h / 2 - gap / 2}, false);
            return;
        }
        win({a.x, a.y, a.w / 2 - gap / 2, a.h}, true);
        win({a.x + a.w / 2 + gap / 2, a.y, a.w / 2 - gap / 2, a.h / 2 - gap / 2}, false);
        win({a.x + a.w / 2 + gap / 2, a.y + a.h / 2 + gap / 2, a.w / 4 - gap, a.h / 2 - gap / 2}, false);
        win({a.x + a.w * .75f + gap / 2, a.y + a.h / 2 + gap / 2, a.w / 4 - gap / 2, a.h / 2 - gap / 2}, false);
    }
};

} // namespace hw::ui
