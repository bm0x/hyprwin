// hyprshell — the Hyprwin shell surface.
//
// A centered, always-on-top terminal-style panel that owns the desktop while
// Hyprwin runs. It is the single place to configure the system, and with
// shell:hide_taskbar / shell:hide_desktop it replaces the Windows taskbar and
// the desktop icons entirely (the taskbar takes the tray with it, which is why
// both flags default to off and why Ctrl+Alt+S is the way back in).
//
// Like hyprbar and hyprwin-settings it is a thin frontend: runtime options go
// to the core over the IPC pipe, file-owned options (theme, bar geometry, the
// shell surface itself) are written into hyprwin.conf through
// updateConfigKeys, which the core picks up on its own reload poll. Nothing
// here keeps state the core does not already own.
//
// Painted with Direct2D/DirectWrite through hw::ui::Gui: no WebView2, no
// extra runtime, one small process that wakes up twice a second (and at 60 fps
// only while something animates).

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "api/HyprwinApi.h"
#include "ui/DesktopDrawer.hpp"
#include "ui/Gui.hpp"
#include "ui/GuideCard.hpp"
#include "ui/SearchOverlay.hpp"
#include "ui/SettingsPanel.hpp"
#include "core/Config.hpp"
#include "core/WidgetManifest.hpp"
#include "ipc/IpcClient.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace {

constexpr wchar_t kWindowClass[] = L"HyprwinShellWindow";
constexpr wchar_t kClockClass[]  = L"HyprwinClockWindow";
constexpr wchar_t kMutexName[]   = L"Local\\hyprwin-shell-singleton";
constexpr wchar_t kVersion[]     = L"0.3.0";
// Another process summoned the running shell (second launch, tray, hotkey).
constexpr UINT kMsgSummon     = WM_APP + 1;
constexpr UINT kMsgOpenSearch = WM_APP + 2;

constexpr UINT    kTimerId         = 1;
constexpr int     kHotKeySearchWin = 101;
constexpr int     kHotKeySearchAlt = 102;
constexpr int     kHotKeyDesktop   = 103;
constexpr UINT    kAnimTimerId  = 2; // 16 ms frames while something animates
constexpr int     kShowAnim     = 9000;
constexpr UINT    kTimerMs      = 500; // caret blink and clock
constexpr int     kRefreshTicks = 4;   // IPC poll every 4th tick (~2 s)
constexpr int     kHeaderHeight = 46;
constexpr int     kChipHeight   = 26;
constexpr int     kInputHeight  = 40;
constexpr int     kRowHeight    = 34;
constexpr int     kRowGap       = 6;
constexpr int     kPad          = 24;
constexpr int     kControlWidth = 230;
constexpr std::size_t kMaxLog  = 300;

enum class Section : int { Welcome = 0, Console, Settings, Widgets, View };

constexpr std::array<Section, 5>        kSections     = {Section::Welcome, Section::Console, Section::Settings, Section::Widgets,
                                                         Section::View};
constexpr std::array<const wchar_t*, 5> kSectionNames = {L"WELCOME", L"CONSOLE", L"SETTINGS", L"WIDGETS", L"VIEW"};

// Welcome and Console are text surfaces: the command input is live there and
// there are no rows to navigate. The others are the settings menus.
bool isConsoleLike(Section section) {
    return section == Section::Welcome || section == Section::Console;
}

void selectSectionValue(Section section);

enum class RowKind { Info, Toggle, Choice, Stepper, Action };

struct Row {
    RowKind     kind   = RowKind::Info;
    std::string label;
    std::string value;
    int         action = 0;
};

enum Action : int {
    A_NONE = 0,
    A_TILING,
    A_RELOAD,
    A_OPEN_CONFIG,
    A_OPEN_SETTINGS,
    A_QUIT,
    A_LAYOUT,
    A_GAPS_IN,
    A_GAPS_OUT,
    A_MFACT,
    A_MCOUNT,
    A_WORKSPACE,
    A_PRESET,
    A_COLOR_BG,
    A_COLOR_FG,
    A_COLOR_ACCENT,
    A_COLOR_BAR_BG,
    A_COLOR_BAR_FG,
    A_COLOR_BAR_ACTIVE,
    A_WIDGETS_RESCAN,
    A_WIDGETS_OPEN,
    A_BAR_ENABLED,
    A_BAR_EDGE,
    A_BAR_SIZE,
    A_HIDE_TASKBAR,
    A_HIDE_DESKTOP,
};

enum class LogKind { Info, Ok, Err, Cmd };

struct LogLine {
    LogKind     kind = LogKind::Info;
    std::string text;
};

struct WidgetEntry {
    std::string name;
    std::string version;
    bool        valid   = false;
    std::string problem;
};

// Everything the shell shows that the core owns, refreshed from `getoption`.
struct Snapshot {
    bool        online      = false;
    std::string version;
    bool        tiling      = true;
    std::string layout      = "dwindle";
    int         gapsIn      = 8;
    int         gapsOut     = 16;
    float       mfact       = 0.6f;
    int         mcount      = 1;
    int         workspace   = 1;
    bool        barEnabled  = true;
    std::string barEdge     = "top";
    int         barSize     = 30;
    bool        hideTaskbar = false;
    bool        hideDesktop = false;
};

// ------------------------------------------------------------------ state

HWND      g_window   = nullptr;
HWND      g_clockWindow = nullptr;
hw::Config g_config;
hw::Theme  g_theme;

struct Font {
    float size;
    bool  bold;
};
constexpr Font g_font{15, false};
constexpr Font g_fontBold{15, true};
constexpr Font g_fontBrand{19, true};
constexpr Font g_fontClock{42, true};
int            g_dpi = 96;
bool           g_animTimer = false;

hw::ui::Gui g_gui;      // main panel
hw::ui::Gui g_clockGui; // desktop clock
hw::ui::SearchOverlay g_search; // spotlight search overlay
hw::ui::DesktopDrawer g_files;  // floating Desktop / Mini File Explorer (Ctrl+Alt+D)
hw::ui::GuideCard     g_guide;  // compact semi-transparent shortcuts guide card
hw::ui::SettingsPanel g_settingsPanel; // shared Settings panel (matches hyprwin-settings.exe)

Snapshot                g_core;
std::vector<WidgetEntry> g_widgets;
std::vector<LogLine>    g_log;

Section g_section    = Section::Welcome;
int     g_selected   = 0;
int     g_hoverRow   = -1;
int     g_hoverChip  = -1;
bool    g_hoverClose = false;
int     g_scroll     = 0;

std::wstring              g_input;
std::size_t               g_caret   = 0;
bool                      g_caretOn = true;
std::vector<std::wstring> g_history;
std::size_t               g_historyPos = 0;

int         g_ticks = 0;
bool        g_wasActive = false;
int         g_shownTick = 0;
std::string g_clock;
std::wstring g_date;

// ------------------------------------------------------------------ colors

using hw::ui::Color;

Color mix(Color a, Color b, double t) { return hw::ui::mix(a, b, static_cast<float>(t)); }

const hw::ui::Tokens& tk() { return g_gui.tk; }
Color themeBg() { return tk().bgBase; }
Color themeFg() { return tk().fgPrimary; }
Color themeAccent() { return tk().accent; }

// ------------------------------------------------------------------ d2d

int px(int logical) {
    return MulDiv(logical, g_dpi, 96);
}

// Layout is RECT/pixel based; Gui draws in DIPs, so convert at the boundary.
float dip(int pixels) { return static_cast<float>(pixels) * 96.f / static_cast<float>(g_dpi); }

hw::ui::Rect toRect(const RECT& r) {
    return {dip(r.left), dip(r.top), dip(r.right - r.left), dip(r.bottom - r.top)};
}

void fill(const RECT& rect, Color color) {
    g_gui.fill(toRect(rect), color);
}

void box(const RECT& rect, Color color) {
    g_gui.stroke(toRect(rect), color);
}

// GDI's RoundRect radius is an ellipse diameter, hence the halving.
void rounded(const RECT& rect, Color background, Color border, int radius) {
    const float r = dip(radius) / 2.f;
    g_gui.fill(toRect(rect), background, r);
    g_gui.stroke(toRect(rect), border, r);
}

void text(const RECT& rect, const std::wstring& value, Color color, const Font& font, UINT flags = DT_LEFT) {
    if (value.empty())
        return;
    const int align = (flags & DT_RIGHT) ? 2 : (flags & DT_CENTER) ? 1 : 0;
    g_gui.text(toRect(rect), value, color, font.size, font.bold, align);
}

int textWidth(const std::wstring& value, const Font& font) {
    return static_cast<int>(std::ceil(g_gui.textWidth(value, font.size, font.bold) * static_cast<float>(g_dpi) / 96.f));
}

// Monospace metrics are uniform, so a sample of ten M's is an exact cell size.
int cellWidth(const Font& font) {
    return std::max(1, static_cast<int>(g_gui.cellWidth(font.size, font.bold) * static_cast<float>(g_dpi) / 96.f));
}

std::wstring widen(const std::string& value) {
    if (value.empty())
        return {};

    const int needed = MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);
    if (needed <= 0)
        return {};

    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), needed);
    return out;
}

std::string narrow(const std::wstring& value) {
    if (value.empty())
        return {};

    const int needed = WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};

    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

// ------------------------------------------------------------------- log

void log(LogKind kind, const std::string& line) {
    g_log.push_back({kind, line});
    if (g_log.size() > kMaxLog)
        g_log.erase(g_log.begin(), g_log.begin() + static_cast<std::ptrdiff_t>(g_log.size() - kMaxLog));
}

void logf(LogKind kind, const char* format, ...) {
    char buffer[512]{};
    va_list args;
    va_start(args, format);
    std::vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    log(kind, buffer);
}

// -------------------------------------------------------- config and core

void updateTransparentClock(HWND hwnd);

void applyShellDwmFrame() {
    if (!g_window)
        return;
    const BOOL     dark   = TRUE;
    const DWORD    round  = 2; // DWMWCP_ROUND
    const COLORREF border = RGB((g_theme.accent >> 16) & 0xFF, (g_theme.accent >> 8) & 0xFF, g_theme.accent & 0xFF);
    DwmSetWindowAttribute(g_window, 20, &dark, sizeof(dark));
    DwmSetWindowAttribute(g_window, 33, &round, sizeof(round));
    DwmSetWindowAttribute(g_window, 34, &border, sizeof(border));
}

void applyTheme() {
    g_theme = g_config.theme;
    g_settingsPanel.config = g_config;
    g_settingsPanel.syncFromConfig();
    g_search.setTheme(g_theme);
    g_files.setTheme(g_theme);
    g_guide.setTheme(g_theme);
    applyShellDwmFrame();
    if (g_clockWindow)
        updateTransparentClock(g_clockWindow);
}

void writeKeys(const std::vector<std::pair<std::string, std::string>>& values) {
    if (!hw::updateConfigKeys(L"hyprwin.conf", values)) {
        log(LogKind::Err, "cannot write hyprwin.conf");
        return;
    }

    g_config = hw::loadConfig(L"hyprwin.conf");
    applyTheme();
    log(LogKind::Ok, "saved to hyprwin.conf (the core reloads it within a second)");
}

bool setOption(const std::string& key, const std::string& value) {
    const std::string reply = hw::ipc::send("setoption " + key + " " + value);
    if (reply.empty()) {
        log(LogKind::Err, "hyprwin core is not running");
        return false;
    }
    if (reply != "ok") {
        log(LogKind::Err, reply);
        return false;
    }
    return true;
}

bool dispatch(const std::string& verb) {
    const std::string reply = hw::ipc::send("dispatch " + verb);
    if (reply.empty()) {
        log(LogKind::Err, "hyprwin core is not running");
        return false;
    }
    if (reply != "ok") {
        log(LogKind::Err, reply);
        return false;
    }
    return true;
}

bool truthy(const std::string& value) {
    return value == "true" || value == "1" || value == "yes" || value == "on";
}

void applyOption(const std::string& key, const std::string& value) {
    if (key == "general:tiling")
        g_core.tiling = truthy(value);
    else if (key == "general:layout")
        g_core.layout = value;
    else if (key == "general:gaps_in")
        g_core.gapsIn = std::atoi(value.c_str());
    else if (key == "general:gaps_out")
        g_core.gapsOut = std::atoi(value.c_str());
    else if (key == "general:workspace")
        g_core.workspace = std::atoi(value.c_str());
    else if (key == "master:mfact")
        g_core.mfact = std::strtof(value.c_str(), nullptr);
    else if (key == "master:mcount")
        g_core.mcount = std::atoi(value.c_str());
    else if (key == "bar:enabled")
        g_core.barEnabled = truthy(value);
    else if (key == "bar:edge")
        g_core.barEdge = value;
    else if (key == "bar:size")
        g_core.barSize = std::atoi(value.c_str());
    else if (key == "shell:hide_taskbar")
        g_core.hideTaskbar = truthy(value);
    else if (key == "shell:hide_desktop")
        g_core.hideDesktop = truthy(value);
}

// Pulls the whole option table. One round trip every couple of seconds is
// enough for a panel that only shows what the core already knows.
void refreshCore() {
    const std::string reply = hw::ipc::send("getoption");
    if (reply.empty()) {
        g_core.online = false;
        return;
    }

    const bool wasOffline = !g_core.online;
    g_core.online         = true;

    std::size_t start = 0;
    while (start <= reply.size()) {
        const std::size_t end  = reply.find('\n', start);
        const std::string line = reply.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start                  = end == std::string::npos ? reply.size() + 1 : end + 1;

        const std::size_t split = line.find(" = ");
        if (split != std::string::npos)
            applyOption(line.substr(0, split), line.substr(split + 3));
    }

    if (wasOffline) {
        const std::string version = hw::ipc::send("version");
        if (!version.empty()) {
            g_core.version = version;
            logf(LogKind::Ok, "core online, version %s", version.c_str());
        }
    }
}

void scanWidgets() {
    g_widgets.clear();

    std::error_code error;
    if (!std::filesystem::exists(L"widgets", error))
        return;

    std::filesystem::directory_iterator it(L"widgets", error), end;
    for (; it != end; it.increment(error)) {
        if (error)
            break;

        std::error_code entryError;
        if (!it->is_directory(entryError))
            continue;

        const hw::WidgetValidationResult result = hw::validateWidgetPackage(it->path());

        WidgetEntry entry;
        entry.name    = result.manifest.name.empty() ? it->path().filename().string() : result.manifest.name;
        entry.version = result.manifest.version;
        entry.valid   = result.valid;
        if (!result.errors.empty())
            entry.problem = result.errors.front();

        g_widgets.push_back(std::move(entry));
    }
}

// ------------------------------------------------------------------ rows

std::string presetName() {
    if (g_theme.bg == 0x1a1b26 && g_theme.accent == 0x7aa2f7)
        return "tokyonight";
    if (g_theme.bg == 0x1e1e2e)
        return "catppuccin";
    if (g_theme.bg == 0x282828)
        return "gruvbox";
    if (g_theme.bg == 0x282a36)
        return "dracula";
    if (g_theme.bg == 0x2e3440)
        return "nord";
    if (g_theme.bg == 0x2d353b)
        return "everforest";
    return "custom";
}

std::string ratioText(float ratio) {
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(ratio));
    return buffer;
}

std::vector<Row> buildRows() {
    std::vector<Row> rows;

    switch (g_section) {
        case Section::Settings:
            break;
        case Section::Widgets:
            rows.push_back({RowKind::Info, "Runtime host", "offline build", A_NONE});
            if (g_widgets.empty())
                rows.push_back({RowKind::Info, "Packages", "none in .\\widgets", A_NONE});
            for (const auto& widget : g_widgets)
                rows.push_back({RowKind::Info, widget.name + (widget.version.empty() ? "" : " " + widget.version),
                                widget.valid ? "ok" : "invalid", A_NONE});
            rows.push_back({RowKind::Action, "Rescan packages", "Rescan", A_WIDGETS_RESCAN});
            rows.push_back({RowKind::Action, "Open widgets folder", "Open", A_WIDGETS_OPEN});
            break;
        case Section::View:
            rows.push_back({RowKind::Toggle, "Bar", g_core.barEnabled ? "ON" : "OFF", A_BAR_ENABLED});
            rows.push_back({RowKind::Choice, "Bar edge", g_core.barEdge, A_BAR_EDGE});
            rows.push_back({RowKind::Stepper, "Bar size", std::to_string(g_core.barSize), A_BAR_SIZE});
            rows.push_back({RowKind::Toggle, "Hide taskbar", g_core.hideTaskbar ? "ON" : "OFF", A_HIDE_TASKBAR});
            rows.push_back({RowKind::Toggle, "Hide desktop icons", g_core.hideDesktop ? "ON" : "OFF", A_HIDE_DESKTOP});
            rows.push_back({RowKind::Info, "Show shell", "Ctrl+Alt+S", A_NONE});
            break;
        case Section::Console: break;
        case Section::Welcome: break;
    }

    return rows;
}

// ----------------------------------------------------------------actions

COLORREF toColor(std::uint32_t color) {
    return RGB(static_cast<int>((color >> 16) & 0xFF), static_cast<int>((color >> 8) & 0xFF), static_cast<int>(color & 0xFF));
}

bool pickColor(COLORREF& current) {
    static COLORREF custom[16]{};
    CHOOSECOLORW    dialog{};
    dialog.lStructSize  = sizeof(dialog);
    dialog.hwndOwner    = g_window;
    dialog.lpCustColors = custom;
    dialog.rgbResult    = current;
    dialog.Flags        = CC_FULLOPEN | CC_RGBINIT;
    if (!ChooseColorW(&dialog))
        return false;

    current = dialog.rgbResult;
    return true;
}

std::uint32_t fromColor(COLORREF color) {
    return (static_cast<std::uint32_t>(GetRValue(color)) << 16) | (static_cast<std::uint32_t>(GetGValue(color)) << 8) |
           static_cast<std::uint32_t>(GetBValue(color));
}

struct Preset {
    const char*   name;
    std::uint32_t bg, fg, accent, barBg, barFg, barActive;
};

constexpr std::array<Preset, 6> kPresets = {{
    {"tokyonight", 0x1a1b26, 0xc0caf5, 0x7aa2f7, 0x16161e, 0xa9b1d6, 0x7aa2f7},
    {"catppuccin", 0x1e1e2e, 0xcdd6f4, 0x89b4fa, 0x181825, 0xa6adc8, 0x89b4fa},
    {"gruvbox", 0x282828, 0xebdbb2, 0x83a598, 0x1d2021, 0xa89984, 0x83a598},
    {"dracula", 0x282a36, 0xf8f8f2, 0xbd93f9, 0x21222c, 0x6272a4, 0xbd93f9},
    {"nord", 0x2e3440, 0xd8dee9, 0x88c0d0, 0x3b4252, 0x7b88a1, 0x88c0d0},
    {"everforest", 0x2d353b, 0xd3c6aa, 0xa7c080, 0x343f44, 0x9da9a0, 0xa7c080},
}};

int presetIndexOf() {
    const std::string name = presetName();
    for (std::size_t i = 0; i < kPresets.size(); ++i) {
        if (name == kPresets[i].name)
            return static_cast<int>(i);
    }
    return 0;
}

int presetIndexOf(const std::string& name) {
    for (std::size_t i = 0; i < kPresets.size(); ++i) {
        if (name == kPresets[i].name)
            return static_cast<int>(i);
    }
    return -1;
}

void applyPreset(int index) {
    const Preset& preset = kPresets[static_cast<std::size_t>(index) % kPresets.size()];

    writeKeys({{"theme:bg", hw::formatColor(preset.bg)},
               {"theme:fg", hw::formatColor(preset.fg)},
               {"theme:accent", hw::formatColor(preset.accent)},
               {"theme:bar_bg", hw::formatColor(preset.barBg)},
               {"theme:bar_fg", hw::formatColor(preset.barFg)},
               {"theme:bar_active", hw::formatColor(preset.barActive)}});

    logf(LogKind::Ok, "theme preset applied: %s", preset.name);
}

void editColor(Action action) {
    std::uint32_t current = g_theme.bg;
    const char*   key     = "theme:bg";

    switch (action) {
        case A_COLOR_FG: current = g_theme.fg; key = "theme:fg"; break;
        case A_COLOR_ACCENT: current = g_theme.accent; key = "theme:accent"; break;
        case A_COLOR_BAR_BG: current = g_theme.barBg; key = "theme:bar_bg"; break;
        case A_COLOR_BAR_FG: current = g_theme.barFg; key = "theme:bar_fg"; break;
        case A_COLOR_BAR_ACTIVE: current = g_theme.barActive; key = "theme:bar_active"; break;
        case A_COLOR_BG:
        default: current = g_theme.bg; key = "theme:bg"; break;
    }

    COLORREF color = toColor(current);
    if (!pickColor(color))
        return;

    writeKeys({{key, hw::formatColor(fromColor(color))}});
}

// ShellExecuteW returns an error code cast to a handle when it fails.
bool launchFailed(HINSTANCE result) {
    return reinterpret_cast<std::uintptr_t>(result) <= 32;
}

void openPath(const std::filesystem::path& path) {
    if (launchFailed(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)))
        logf(LogKind::Err, "cannot open %s", path.filename().string().c_str());
}

void openWidgetsFolder() {
    std::error_code error;
    std::filesystem::create_directories(L"widgets", error);
    openPath(L"widgets");
}

void runAction(int action, int delta) {
    switch (action) {
        case A_NONE: return;
        case A_TILING: setOption("general:tiling", g_core.tiling ? "false" : "true"); break;
        case A_RELOAD:
            g_config = hw::loadConfig(L"hyprwin.conf");
            applyTheme();
            log(LogKind::Ok, "hyprwin.conf re-read; the core reloads it on its own poll");
            break;
        case A_OPEN_CONFIG: openPath(L"hyprwin.conf"); break;
        case A_OPEN_SETTINGS: openPath(std::filesystem::path(L".") / L"hyprwin-settings.exe"); break;
        case A_QUIT:
            if (dispatch("quit"))
                log(LogKind::Ok, "quitting, the desktop is being restored");
            break;
        case A_LAYOUT: {
            static const std::array<const char*, 3> kLayouts = {"dwindle", "master", "monocle"};
            int                                     index    = 0;
            for (std::size_t i = 0; i < kLayouts.size(); ++i) {
                if (g_core.layout == kLayouts[i])
                    index = static_cast<int>(i);
            }
            index = (index + (delta == 0 ? 1 : delta) + 3) % 3;
            setOption("general:layout", kLayouts[static_cast<std::size_t>(index)]);
            break;
        }
        case A_GAPS_IN:
            setOption("general:gaps_in", std::to_string(std::clamp(g_core.gapsIn + (delta == 0 ? 2 : delta * 2), 0, 64)));
            break;
        case A_GAPS_OUT:
            setOption("general:gaps_out", std::to_string(std::clamp(g_core.gapsOut + (delta == 0 ? 4 : delta * 4), 0, 128)));
            break;
        case A_MFACT:
            setOption("master:mfact", ratioText(std::clamp(g_core.mfact + static_cast<float>(delta == 0 ? 1 : delta) * 0.05f, 0.1f, 0.9f)));
            break;
        case A_MCOUNT: setOption("master:mcount", std::to_string(std::clamp(g_core.mcount + (delta == 0 ? 1 : delta), 1, 9))); break;
        case A_WORKSPACE: {
            const int next = ((g_core.workspace - 1 + (delta == 0 ? 1 : delta)) % 9 + 9) % 9 + 1;
            dispatch("workspace " + std::to_string(next));
            break;
        }
        case A_PRESET: {
            const int next = (presetIndexOf() + (delta == 0 ? 1 : delta) + static_cast<int>(kPresets.size())) %
                             static_cast<int>(kPresets.size());
            applyPreset(next);
            break;
        }
        case A_COLOR_BG:
        case A_COLOR_FG:
        case A_COLOR_ACCENT:
        case A_COLOR_BAR_BG:
        case A_COLOR_BAR_FG:
        case A_COLOR_BAR_ACTIVE: editColor(static_cast<Action>(action)); break;
        case A_WIDGETS_RESCAN:
            scanWidgets();
            logf(LogKind::Info, "%lu widget package(s) found", static_cast<unsigned long>(g_widgets.size()));
            break;
        case A_WIDGETS_OPEN: openWidgetsFolder(); break;
        case A_BAR_ENABLED: writeKeys({{"bar:enabled", g_core.barEnabled ? "false" : "true"}}); break;
        case A_BAR_EDGE: {
            static const std::array<const char*, 4> kEdges = {"top", "bottom", "left", "right"};
            int                                     index  = 0;
            for (std::size_t i = 0; i < kEdges.size(); ++i) {
                if (g_core.barEdge == kEdges[i])
                    index = static_cast<int>(i);
            }
            index = (index + (delta == 0 ? 1 : delta) + 4) % 4;
            writeKeys({{"bar:edge", kEdges[static_cast<std::size_t>(index)]}});
            break;
        }
        case A_BAR_SIZE:
            writeKeys({{"bar:size", std::to_string(std::clamp(g_core.barSize + (delta == 0 ? 2 : delta * 2), 8, 128))}});
            break;
        case A_HIDE_TASKBAR: writeKeys({{"shell:hide_taskbar", g_core.hideTaskbar ? "false" : "true"}}); break;
        case A_HIDE_DESKTOP: writeKeys({{"shell:hide_desktop", g_core.hideDesktop ? "false" : "true"}}); break;
    }

    refreshCore();
}

// -------------------------------------------------------------- commands

const std::array<const char*, 24> kCommands = {
    "help",   "welcome", "status", "version", "ping",   "reload", "clear",  "quit",   "tiling", "layout",  "gapsin", "gapsout",
    "mfact",  "mcount", "workspace", "ws",  "bar",    "theme",  "view",   "widgets", "open",   "settings", "config", "shell"};

void printHelp() {
    log(LogKind::Info, "help                    this list");
    log(LogKind::Info, "welcome                 back to the landing page (home)");
    log(LogKind::Info, "status                  core, layout, workspace, gaps, bar, surface");
    log(LogKind::Info, "version | ping          core identity and liveness");
    log(LogKind::Info, "reload                  re-read hyprwin.conf now");
    log(LogKind::Info, "tiling [on|off]         toggle window tiling");
    log(LogKind::Info, "layout <name>           dwindle | master | monocle | next");
    log(LogKind::Info, "gapsin <px>  gapsout <px>");
    log(LogKind::Info, "mfact <0.10..0.90>      master column width ratio");
    log(LogKind::Info, "mcount <1..9>           number of master windows");
    log(LogKind::Info, "workspace <1..9>        switch workspace (ws)");
    log(LogKind::Info, "bar [on|off]            bar edge <e>  ·  bar size <px>");
    log(LogKind::Info, "theme <preset>          tokyonight catppuccin gruvbox dracula nord everforest");
    log(LogKind::Info, "theme bg|fg|accent|bar_bg|bar_fg|bar_active <#rrggbb>");
    log(LogKind::Info, "view taskbar <on|off>   view desktop <on|off>");
    log(LogKind::Info, "widgets                 open widgets | open config | open settings");
    log(LogKind::Info, "clear (Ctrl+L)          quit - restores the desktop");
    log(LogKind::Info, "");
    log(LogKind::Info, "The SYSTEM / LAYOUT / THEME / WIDGETS / VIEW menus above show the same");
    log(LogKind::Info, "values. Esc hides this panel, Ctrl+Alt+S brings it back.");
}

void printStatus() {
    logf(LogKind::Info, "core        %s %s", g_core.online ? "online" : "offline", g_core.version.c_str());
    logf(LogKind::Info, "layout      %s   tiling %s   workspace %d", g_core.layout.c_str(), g_core.tiling ? "on" : "off",
         g_core.workspace);
    logf(LogKind::Info, "gaps        in %d  out %d   master %s x%d", g_core.gapsIn, g_core.gapsOut, ratioText(g_core.mfact).c_str(),
         g_core.mcount);
    logf(LogKind::Info, "bar         %s  edge %s  size %d", g_core.barEnabled ? "on" : "off", g_core.barEdge.c_str(), g_core.barSize);
    logf(LogKind::Info, "surface     taskbar %s  desktop icons %s", g_core.hideTaskbar ? "hidden" : "visible",
         g_core.hideDesktop ? "hidden" : "visible");
    logf(LogKind::Info, "theme       %s  (%s)", presetName().c_str(), hw::formatColor(g_theme.bg).c_str());
}

void printTheme() {
    logf(LogKind::Info, "theme:bg         %s", hw::formatColor(g_theme.bg).c_str());
    logf(LogKind::Info, "theme:fg         %s", hw::formatColor(g_theme.fg).c_str());
    logf(LogKind::Info, "theme:accent     %s", hw::formatColor(g_theme.accent).c_str());
    logf(LogKind::Info, "theme:bar_bg     %s", hw::formatColor(g_theme.barBg).c_str());
    logf(LogKind::Info, "theme:bar_fg     %s", hw::formatColor(g_theme.barFg).c_str());
    logf(LogKind::Info, "theme:bar_active %s", hw::formatColor(g_theme.barActive).c_str());
}

std::vector<std::string> tokenize(const std::string& line) {
    std::vector<std::string> tokens;
    std::size_t              start = 0;
    while (start < line.size()) {
        while (start < line.size() && line[start] == ' ')
            ++start;
        if (start >= line.size())
            break;

        const std::size_t end = line.find(' ', start);
        tokens.push_back(line.substr(start, end == std::string::npos ? std::string::npos : end - start));
        start = end == std::string::npos ? line.size() : end + 1;
    }
    return tokens;
}

bool need(const std::vector<std::string>& tokens, std::size_t count, const char* usage) {
    if (tokens.size() >= count)
        return true;

    logf(LogKind::Err, "usage: %s", usage);
    return false;
}

void exec(const std::wstring& raw) {
    std::string line = narrow(raw);
    while (!line.empty() && line.front() == ' ')
        line.erase(line.begin());
    while (!line.empty() && line.back() == ' ')
        line.pop_back();
    if (line.empty())
        return;

    if (!raw.empty()) {
        g_history.push_back(raw);
        if (g_history.size() > 64)
            g_history.erase(g_history.begin());
    }

    log(LogKind::Cmd, "> " + line);

    const std::vector<std::string> tokens = tokenize(line);
    const std::string&             verb   = tokens.front();

    if (verb == "help" || verb == "?") {
        printHelp();
    } else if (verb == "clear") {
        g_log.clear();
        g_scroll = 0;
    } else if (verb == "status") {
        refreshCore();
        printStatus();
    } else if (verb == "version") {
        const std::string reply = hw::ipc::send("version");
        log(reply.empty() ? LogKind::Err : LogKind::Ok, reply.empty() ? "hyprwin core is not running" : reply);
    } else if (verb == "ping") {
        const std::string reply = hw::ipc::send("ping");
        log(reply == "pong" ? LogKind::Ok : LogKind::Err, reply.empty() ? "hyprwin core is not running" : reply);
    } else if (verb == "reload") {
        runAction(A_RELOAD, 0);
    } else if (verb == "quit") {
        if (dispatch("quit"))
            log(LogKind::Ok, "quitting, the desktop is being restored");
    } else if (verb == "tiling") {
        const bool next = tokens.size() < 2 ? !g_core.tiling : truthy(tokens[1]);
        setOption("general:tiling", next ? "true" : "false");
    } else if (verb == "layout") {
        if (tokens.size() < 2 || tokens[1] == "next")
            dispatch("layout next");
        else if (tokens[1] == "dwindle" || tokens[1] == "master" || tokens[1] == "monocle")
            setOption("general:layout", tokens[1]);
        else
            logf(LogKind::Err, "unknown layout: %s", tokens[1].c_str());
    } else if (verb == "gapsin") {
        if (need(tokens, 2, "gapsin <px>"))
            setOption("general:gaps_in", tokens[1]);
    } else if (verb == "gapsout") {
        if (need(tokens, 2, "gapsout <px>"))
            setOption("general:gaps_out", tokens[1]);
    } else if (verb == "mfact") {
        if (need(tokens, 2, "mfact <0.10..0.90>"))
            setOption("master:mfact", tokens[1]);
    } else if (verb == "mcount") {
        if (need(tokens, 2, "mcount <1..9>"))
            setOption("master:mcount", tokens[1]);
    } else if (verb == "workspace" || verb == "ws") {
        if (need(tokens, 2, "workspace <1..9>"))
            dispatch("workspace " + tokens[1]);
    } else if (verb == "bar") {
        if (tokens.size() < 2)
            logf(LogKind::Info, "bar %s  edge %s  size %d", g_core.barEnabled ? "on" : "off", g_core.barEdge.c_str(), g_core.barSize);
        else if (tokens[1] == "on" || tokens[1] == "off")
            writeKeys({{"bar:enabled", tokens[1] == "on" ? "true" : "false"}});
        else if (tokens[1] == "edge" && need(tokens, 3, "bar edge <top|bottom|left|right>"))
            writeKeys({{"bar:edge", tokens[2]}});
        else if (tokens[1] == "size" && need(tokens, 3, "bar size <px>"))
            writeKeys({{"bar:size", tokens[2]}});
        else
            log(LogKind::Err, "usage: bar [on|off|edge <e>|size <px>]");
    } else if (verb == "theme") {
        if (tokens.size() < 2 || tokens[1] == "list")
            printTheme();
        else if (tokens[1] == "preset" && need(tokens, 3, "theme preset <name>")) {
            const int index = presetIndexOf(tokens[2]);
            if (index < 0)
                logf(LogKind::Err, "unknown preset: %s", tokens[2].c_str());
            else
                applyPreset(index);
        } else if (tokens[1] == "set" && need(tokens, 4, "theme set <key> <#rrggbb>"))
            writeKeys({{tokens[2], tokens[3]}});
        else {
            // `theme nord` is the short form of `theme preset nord`.
            const int index = presetIndexOf(tokens[1]);
            if (index < 0)
                log(LogKind::Err, "usage: theme [list|<preset>|preset <name>|set <key> <hex>]");
            else
                applyPreset(index);
        }
    } else if (verb == "view") {
        if (tokens.size() < 2)
            logf(LogKind::Info, "taskbar %s  desktop icons %s", g_core.hideTaskbar ? "hidden" : "visible",
                 g_core.hideDesktop ? "hidden" : "visible");
        else if (tokens[1] == "taskbar" && need(tokens, 3, "view taskbar <on|off>"))
            writeKeys({{"shell:hide_taskbar", truthy(tokens[2]) ? "true" : "false"}});
        else if (tokens[1] == "desktop" && need(tokens, 3, "view desktop <on|off>"))
            writeKeys({{"shell:hide_desktop", truthy(tokens[2]) ? "true" : "false"}});
        else
            log(LogKind::Err, "usage: view [taskbar|desktop] <on|off>");
    } else if (verb == "widgets") {
        scanWidgets();
        if (g_widgets.empty())
            log(LogKind::Info, "no widget packages in .\\widgets");
        for (const auto& widget : g_widgets) {
            if (widget.valid)
                logf(LogKind::Ok, "%s %s  ok", widget.name.c_str(), widget.version.c_str());
            else
                logf(LogKind::Err, "%s  %s", widget.name.c_str(), widget.problem.c_str());
        }
    } else if (verb == "settings") {
        // The shell is the settings surface; the external panel is only the
        // fallback for when this shell cannot run at all.
        selectSectionValue(Section::Settings);
        log(LogKind::Info, "settings live in SYSTEM / LAYOUT / THEME / WIDGETS / VIEW");
    } else if (verb == "welcome" || verb == "home") {
        selectSectionValue(Section::Welcome);
    } else if (verb == "open" && tokens.size() > 1 && tokens[1] == "settings") {
        openPath(std::filesystem::path(L".") / L"hyprwin-settings.exe");
    } else if (verb == "config" || (verb == "open" && tokens.size() > 1 && tokens[1] == "config")) {
        openPath(L"hyprwin.conf");
    } else if (verb == "shell") {
        log(LogKind::Info, "this panel is already the shell: Esc hides it, Ctrl+Alt+S shows it");
    } else if (verb == "open") {
        openWidgetsFolder();
    } else
        logf(LogKind::Err, "unknown command: %s (try help)", verb.c_str());

    refreshCore();
}

void complete() {
    if (g_input.find(L' ') != std::wstring::npos)
        return;

    std::vector<std::wstring> matches;
    for (const char* candidate : kCommands) {
        const std::wstring value = widen(candidate);
        if (value.rfind(g_input, 0) == 0)
            matches.push_back(value);
    }

    if (matches.empty())
        return;

    if (matches.size() == 1) {
        g_input = matches.front() + L" ";
        g_caret = g_input.size();
        return;
    }

    std::wstring common = matches.front();
    for (const auto& match : matches) {
        std::size_t index = 0;
        while (index < common.size() && index < match.size() && common[index] == match[index])
            ++index;
        common.resize(index);
    }
    g_input = common;
    g_caret = g_input.size();

    std::string joined;
    for (const auto& match : matches) {
        if (!joined.empty())
            joined += "  ";
        joined += narrow(match);
    }
    log(LogKind::Info, joined);
}

// ---------------------------------------------------------------- layout

struct Panel {
    RECT header{};
    RECT chips{};
    RECT body{};
    RECT input{};
};

RECT clientRect() {
    RECT rect{};
    GetClientRect(g_window, &rect);
    return rect;
}

Panel computePanel(const RECT& client) {
    Panel panel;
    panel.header = {0, 0, client.right, px(kHeaderHeight)};
    panel.chips  = {0, panel.header.bottom, client.right, panel.header.bottom + px(kChipHeight) + px(12)};
    panel.input  = {0, client.bottom - px(kInputHeight), client.right, client.bottom};
    panel.body   = {0, panel.chips.bottom, client.right, panel.input.top};
    return panel;
}

std::vector<RECT> chipRects(const Panel& panel) {
    std::vector<RECT> rects;
    int               x      = px(kPad);
    const int         top    = panel.chips.top + px(6);
    const int         bottom = top + px(kChipHeight);

    for (std::size_t i = 0; i < kSections.size(); ++i) {
        const int width = textWidth(kSectionNames[i], g_fontBold) + px(28);
        rects.push_back({x, top, x + width, bottom});
        x += width + px(8);
    }
    return rects;
}

std::vector<RECT> rowRects(const Panel& panel, std::size_t count) {
    std::vector<RECT> rects;
    int               y      = panel.body.top + px(26);
    const int         left   = px(kPad);
    const int         right  = clientRect().right - px(kPad);
    const int         height = px(kRowHeight);

    for (std::size_t i = 0; i < count; ++i) {
        rects.push_back({left, y, right, y + height});
        y += height + px(kRowGap);
    }
    return rects;
}

// Right-hand control block of a row. Split so the left/right halves can be
// clicked and nudged with the arrow keys.
struct Control {
    RECT full{};
    RECT left{};
    RECT right{};
};

Control controlOf(const RECT& row) {
    Control control;
    const int width  = px(kControlWidth);
    const int top    = row.top + px(5);
    const int bottom = row.bottom - px(5);
    control.full     = {row.right - width, top, row.right, bottom};

    const int third = (control.full.right - control.full.left) / 3;
    control.left    = {control.full.left, top, control.full.left + third, bottom};
    control.right   = {control.full.right - third, top, control.full.right, bottom};
    return control;
}

// ----------------------------------------------------------------- paint

void paintControl(const RECT& row, const Row& item, bool selected) {
    const Control control = controlOf(row);
    const int     midY    = (row.top + row.bottom) / 2;

    switch (item.kind) {
        case RowKind::Info:
            text(control.full, widen(item.value), tk().fgSecondary, g_font, DT_RIGHT);
            break;
        case RowKind::Toggle: {
            const bool     on     = item.value == "ON";
            const int      x      = control.full.right - px(74);
            const Color track  = on ? themeAccent() : mix(themeBg(), themeFg(), 0.2);
            const Color border = on ? themeAccent() : mix(themeBg(), themeFg(), 0.35);

            rounded({x, midY - px(8), x + px(26), midY + px(8)}, track, border, px(8));
            const int knob = on ? x + px(13) : x + px(4);
            fill({knob, midY - px(5), knob + px(10), midY + px(5)}, on ? themeBg() : tk().fgSecondary);

            text({x - px(52), row.top, x - px(8), row.bottom}, widen(item.value),
                 on ? themeAccent() : tk().fgSecondary, g_fontBold, DT_RIGHT);
            break;
        }
        case RowKind::Stepper: {
            const Color border  = selected ? themeAccent() : mix(themeBg(), themeFg(), 0.28);
            const Color surface = tk().bgElevated;

            rounded(control.left, surface, border, px(5));
            rounded(control.right, surface, border, px(5));
            text(control.left, L"\x2212", themeFg(), g_fontBold, DT_CENTER);
            text(control.right, L"+", themeFg(), g_fontBold, DT_CENTER);

            text({control.left.right, row.top, control.right.left, row.bottom}, widen(item.value), themeFg(), g_font, DT_CENTER);
            break;
        }
        case RowKind::Choice: {
            const Color arrow = selected ? themeAccent() : tk().fgSecondary;

            text({control.full.left, row.top, control.full.left + px(22), row.bottom}, L"\x2039", arrow, g_fontBold, DT_CENTER);
            text({control.full.right - px(22), row.top, control.full.right, row.bottom}, L"\x203A", arrow, g_fontBold, DT_CENTER);
            text({control.full.left + px(22), row.top, control.full.right - px(22), row.bottom}, widen(item.value), themeFg(),
                 g_font, DT_CENTER);
            break;
        }
        case RowKind::Action: {
            const std::wstring label = widen(item.value.empty() ? "Enter" : item.value);
            const int          width = textWidth(label, g_font) + px(26);
            const RECT         button{control.full.right - width, row.top + px(4), control.full.right, row.bottom - px(4)};

            rounded(button, selected ? themeAccent() : tk().bgElevated,
                    selected ? themeAccent() : mix(themeBg(), themeFg(), 0.32), px(5));
            text(button, label, selected ? themeBg() : tk().fgSecondary, g_font, DT_CENTER);
            break;
        }
    }
}

void paintHeader(const RECT& client, const Panel& panel) {
    const int pad = px(kPad);

    fill(panel.header, tk().bgSurface);
    fill({0, panel.header.bottom - px(2), client.right, panel.header.bottom}, themeAccent());

    const int brandW = textWidth(L"HYPRWIN//SHELL", g_fontBrand);
    text({pad, 0, pad + brandW + px(8), panel.header.bottom}, L"HYPRWIN//SHELL", themeFg(), g_fontBrand);
    text({pad + brandW + px(14), 0, pad + brandW + px(120), panel.header.bottom}, L"v" + std::wstring(kVersion),
         tk().fgSecondary, g_font);

    // Status cluster, right to left: clock, workspace, layout, core state.
    int x = client.right - px(56);

    const auto drawRight = [&](const std::wstring& value, const Font& font, Color color, int gap) {
        const int width = textWidth(value, font);
        text({x - width, 0, x, panel.header.bottom}, value, color, font, DT_RIGHT);
        x -= width + px(gap);
    };

    if (!g_clock.empty())
        drawRight(widen(g_clock), g_font, tk().fgSecondary, 18);
    drawRight(L"ws " + std::to_wstring(g_core.workspace), g_font, tk().fgSecondary, 18);
    drawRight(widen(g_core.layout), g_fontBold, themeAccent(), 18);

    const std::wstring state = g_core.online ? L"core online" : L"core offline";
    const int          width = textWidth(state, g_font);
    const int          dotX  = x - width - px(14);
    fill({dotX, (panel.header.bottom - px(10)) / 2, dotX + px(8), (panel.header.bottom + px(10)) / 2},
         g_core.online ? tk().ok : tk().error);
    text({x - width, 0, x, panel.header.bottom}, state, tk().fgSecondary, g_font, DT_RIGHT);

    const RECT closeBox{client.right - px(44), 0, client.right, panel.header.bottom};
    const float hot = g_gui.anim(100, g_hoverClose ? 1.f : 0.f);
    if (hot > 0.f) {
        g_gui.fill(toRect(closeBox), hw::ui::withAlpha(tk().fgPrimary, 0.14f * hot));
        const float cx = dip((closeBox.left + closeBox.right) / 2), cy = dip(panel.header.bottom / 2), d = dip(px(7));
        g_gui.line(cx - d, cy - d, cx + d, cy + d, themeFg(), 1.5f);
        g_gui.line(cx + d, cy - d, cx - d, cy + d, themeFg(), 1.5f);
    }
}

void paintChips(const Panel& panel) {
    const std::vector<RECT> rects = chipRects(panel);

    for (std::size_t i = 0; i < rects.size(); ++i) {
        const bool active = kSections[i] == g_section;
        const float hover = g_gui.anim(200 + static_cast<int>(i), static_cast<int>(i) == g_hoverChip ? 1.f : 0.f);
        const float act   = g_gui.anim(220 + static_cast<int>(i), active ? 1.f : 0.f);
        const RECT rect   = rects[i];

        const Color background = mix(mix(tk().bgSurface, tk().bgElevated, hover), themeAccent(), act);
        const Color border     = mix(mix(tk().borderSubtle, themeAccent(), hover), themeAccent(), act);
        const Color label      = mix(mix(tk().fgSecondary, themeFg(), hover), tk().accentFg, act);
        rounded(rect, background, border, px(12));
        text(rect, kSectionNames[i], label, g_fontBold, DT_CENTER);
    }
}

// The landing surface: what the system is, what can be done and how to start.
// It is deliberately not a settings page: the menus above configure things,
// this page only explains them.
void paintWelcome(const Panel& panel) {
    const RECT area  = panel.body;
    const int  pad   = px(kPad);
    const int  left  = area.left + pad;
    const int  right = area.right - pad;

    int y = area.top + pad;

    text({left, y, right, y + px(44)}, L"HYPRWIN", themeAccent(), g_fontBrand);
    y += px(42);
    text({left, y, right, y + px(22)}, L"your desktop shell \x2014 windows, workspaces and settings in one place",
         tk().fgSecondary, g_font);
    y += px(30);

    const std::wstring status = g_core.online ? widen("core " + g_core.version + " online") : std::wstring(L"core offline \x2014 start hyprwin.exe");
    text({left, y, right, y + px(22)}, status, g_core.online ? tk().ok : tk().error, g_font);
    y += px(26);

    const auto heading = [&](const wchar_t* label) {
        y += px(10);
        text({left, y, right, y + px(20)}, label, tk().fgDisabled, g_fontBold);
        y += px(24);
    };

    const auto line = [&](const wchar_t* key, const wchar_t* detail) {
        text({left, y, left + px(230), y + px(22)}, key, themeAccent(), g_fontBold);
        text({left + px(240), y, right, y + px(22)}, detail, tk().fgSecondary, g_font);
        y += px(22);
    };

    heading(L"WHAT YOU CAN DO");
    line(L"help", L"every command, with arguments");
    line(L"theme nord", L"restyle the bar and this panel (6 presets)");
    line(L"layout master", L"dwindle | master | monocle");
    line(L"view taskbar on", L"reclaim the screen while Hyprwin runs");
    line(L"widgets", L"inspect and validate widget packages");
    line(L"quit", L"stop Hyprwin and restore the desktop");

    heading(L"SHORTCUTS");
    line(L"Ctrl+Alt+S", L"open this panel anywhere");
    line(L"Ctrl+Alt+T", L"toggle tiling");
    line(L"Ctrl+Alt+1..9", L"switch workspace");
    line(L"Esc", L"hide \x2014 the panel returns when the desktop is focused");

    heading(L"START HERE");
    text({left, y, right, y + px(22)}, L"type a command below, or open a menu above: SYSTEM, LAYOUT, THEME, WIDGETS, VIEW.",
         tk().fgSecondary, g_font);
}

void paintConsole(const Panel& panel) {
    const RECT area = panel.body;
    const int  pad  = px(kPad);

    const int columns = std::max(20, static_cast<int>(area.right - area.left - pad * 2) / cellWidth(g_font));
    const int lineH   = px(19);

    // Greedy wrap: the font is monospaced, so a character count is exact.
    std::vector<std::pair<LogKind, std::wstring>> lines;
    for (const auto& entry : g_log) {
        const std::wstring value = widen(entry.text);
        if (value.empty()) {
            lines.push_back({entry.kind, std::wstring()});
            continue;
        }
        std::size_t start = 0;
        while (start < value.size()) {
            lines.push_back({entry.kind, value.substr(start, static_cast<std::size_t>(columns))});
            start += static_cast<std::size_t>(columns);
        }
    }

    const int visible = std::max(1, static_cast<int>(area.bottom - area.top - pad * 2) / lineH);
    const int total   = static_cast<int>(lines.size());
    g_scroll          = std::clamp(g_scroll, 0, std::max(0, total - visible));

    const int end   = total - g_scroll;
    const int start = std::max(0, end - visible);

    int y = area.top + pad;
    for (int i = start; i < end; ++i) {
        const LogKind    kind  = lines[static_cast<std::size_t>(i)].first;
        const std::wstring& value = lines[static_cast<std::size_t>(i)].second;

        Color color = tk().fgSecondary;
        switch (kind) {
            case LogKind::Ok: color = tk().ok; break;
            case LogKind::Err: color = tk().error; break;
            case LogKind::Cmd: color = themeAccent(); break;
            case LogKind::Info: color = tk().fgSecondary; break;
        }

        text({pad, y, area.right - pad, y + lineH}, value, color, g_font);
        y += lineH;
    }
}

void paintRows(const Panel& panel) {
    const std::vector<Row>  rows  = buildRows();
    const std::vector<RECT> rects = rowRects(panel, rows.size());

    // A hairline marks the column header area; the section itself is already
    // spelled out by the active chip.
    fill({px(kPad), panel.body.top + px(16), clientRect().right - px(kPad), panel.body.top + px(17)},
         mix(themeBg(), themeFg(), 0.18));

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const RECT rect = rects[i];
        if (rect.top >= panel.body.bottom)
            break;

        const bool selected = static_cast<int>(i) == g_selected;
        const bool hovered  = static_cast<int>(i) == g_hoverRow;

        const float hot = g_gui.anim(300 + static_cast<int>(i), hovered ? 1.f : 0.f);
        const float sel = g_gui.anim(400 + static_cast<int>(i), selected ? 1.f : 0.f);
        fill(rect, mix(mix(themeBg(), tk().bgSurface, hot), tk().bgElevated, sel));
        if (selected)
            fill({rect.left, rect.top, rect.left + px(3), rect.bottom}, themeAccent());

        text({rect.left + px(14), rect.top, rect.right - px(kControlWidth) - px(20), rect.bottom}, widen(rows[i].label),
             selected ? themeFg() : tk().fgSecondary, g_font);

        paintControl(rect, rows[i], selected);
    }
}

void paintInput(const Panel& panel) {
    const int pad = px(kPad);

    fill(panel.input, tk().bgSurface);
    const bool hasFocus = (GetFocus() == g_window);
    fill({0, panel.input.top, clientRect().right, panel.input.top + px(1)}, hasFocus ? themeAccent() : mix(themeBg(), themeFg(), 0.24));

    text({pad, panel.input.top, pad + px(18), panel.input.bottom}, L">", themeAccent(), g_fontBold);

    const int textX = pad + px(22);
    if (g_input.empty()) {
        text({textX + px(4), panel.input.top, clientRect().right - px(kPad) - px(340), panel.input.bottom},
             L"Escribe un comando (quit, reload, theme...)", tk().fgDisabled, g_font);
    } else {
        text({textX, panel.input.top, clientRect().right - px(kPad), panel.input.bottom}, g_input, themeFg(), g_font);
    }

    if (g_caretOn) {
        const int caretX = textX + textWidth(g_input.substr(0, g_caret), g_font);
        const int midY   = (panel.input.top + panel.input.bottom) / 2;
        fill({caretX, midY - px(9), caretX + px(2), midY + px(9)}, themeAccent());
    }

    const std::wstring hint = L"Esc hide  \x2502  Ctrl+Alt+S show  \x2502  Tab completes";
    text({clientRect().right - px(kPad) - px(360), panel.input.top, clientRect().right - px(kPad), panel.input.bottom}, hint,
         tk().fgDisabled, g_font, DT_RIGHT);
}

void paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    BeginPaint(hwnd, &ps);

    RECT client{};
    GetClientRect(hwnd, &client);
    if (client.right > 0 && client.bottom > 0 && g_gui.begin()) {
        g_gui.tk = hw::ui::tokensFromTheme(g_theme);
        const Panel panel = computePanel(client);

        // Show animation: content slides up a few DIPs while it fades in from the
        // background color. Instant when animations are reduced.
        const float shown = g_gui.anim(kShowAnim, 1.f);
        g_gui.translate(0, (1.f - shown) * 10.f);

        paintHeader(client, panel);
        paintChips(panel);

        g_gui.pushClip(toRect(panel.body));
        if (g_section == Section::Welcome)
            paintWelcome(panel);
        else if (g_section == Section::Console)
            paintConsole(panel);
        else if (g_section == Section::Settings) {
            hw::ui::Rect area = toRect(panel.body);
            area.x += 12.f;
            area.y += 8.f;
            area.w -= 24.f;
            area.h -= 16.f;
            g_settingsPanel.draw(g_gui, hwnd, area, 5000);
        } else
            paintRows(panel);
        g_gui.popClip();

        paintInput(panel);
        g_gui.resetTransform();
        if (shown < 1.f)
            g_gui.fill({0, 0, g_gui.width(), g_gui.height()}, hw::ui::withAlpha(tk().bgBase, 1.f - shown));
        box(client, tk().borderSubtle);

        const bool again = g_gui.end();
        if (again && !g_animTimer) {
            SetTimer(hwnd, kAnimTimerId, 16, nullptr);
            g_animTimer = true;
        } else if (!again && g_animTimer) {
            KillTimer(hwnd, kAnimTimerId);
            g_animTimer = false;
        }
    }

    EndPaint(hwnd, &ps);
}
void invalidate() {
    InvalidateRect(g_window, nullptr, FALSE);
}

void invalidateInput() {
    const Panel panel = computePanel(clientRect());
    InvalidateRect(g_window, &panel.input, FALSE);
}

void invalidateHeader() {
    const Panel panel = computePanel(clientRect());
    InvalidateRect(g_window, &panel.header, FALSE);
}

// Renders the desktop clock onto a 32-bit premultiplied DIB with Direct2D /
// DirectWrite and presents it via UpdateLayeredWindow so the background is
// completely transparent (no opaque square box).
void updateTransparentClock(HWND hwnd) {
    if (!hwnd || !g_clockGui.d2d() || !g_clockGui.dwrite())
        return;

    RECT wr{};
    GetWindowRect(hwnd, &wr);
    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    if (w <= 0 || h <= 0)
        return;

    const float dpi   = static_cast<float>(GetDpiForWindow(hwnd));
    const float scale = dpi / 96.f;
    const float dw    = w / scale;
    const float dh    = h / scale;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = w;
    bmi.bmiHeader.biHeight      = -h; // top-down
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void*   bits   = nullptr;
    HDC     screen = GetDC(nullptr);
    HDC     memDC  = CreateCompatibleDC(screen);
    HBITMAP dib    = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = SelectObject(memDC, dib);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);

    hw::ui::ComPtr<ID2D1DCRenderTarget> dcRt;
    if (SUCCEEDED(g_clockGui.d2d()->CreateDCRenderTarget(&props, dcRt.put()))) {
        const RECT bindRect{0, 0, w, h};
        if (SUCCEEDED(dcRt->BindDC(memDC, &bindRect))) {
            dcRt->BeginDraw();
            dcRt->Clear(D2D1::ColorF(0, 0, 0, 0)); // 100% transparent

            const auto tkc = hw::ui::tokensFromTheme(g_theme);
            auto toD2D = [](hw::ui::Color c) { return D2D1_COLOR_F{c.r, c.g, c.b, c.a}; };

            hw::ui::ComPtr<ID2D1SolidColorBrush> brush;
            dcRt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), brush.put());

            auto drawText = [&](const std::wstring& s, float size, bool bold, hw::ui::Color col, D2D1_RECT_F r) {
                hw::ui::ComPtr<IDWriteTextFormat> fmt;
                if (FAILED(g_clockGui.dwrite()->CreateTextFormat(g_clockGui.fontName().c_str(), g_clockGui.bundledFonts(),
                                                                 bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_REGULAR,
                                                                 DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"es-ES",
                                                                 fmt.put())))
                    return;
                fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

                // Subtle drop shadow for legibility on any wallpaper
                brush->SetColor(D2D1_COLOR_F{0.f, 0.f, 0.f, 0.55f});
                D2D1_RECT_F sr{r.left + 1.5f, r.top + 2.f, r.right + 1.5f, r.bottom + 2.f};
                dcRt->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt.p, sr, brush.p, D2D1_DRAW_TEXT_OPTIONS_NONE);

                brush->SetColor(toD2D(col));
                dcRt->DrawText(s.c_str(), static_cast<UINT32>(s.size()), fmt.p, r, brush.p, D2D1_DRAW_TEXT_OPTIONS_NONE);
            };

            drawText(widen(g_clock), 52.f, true, tkc.fgPrimary, {8.f, 4.f, dw - 12.f, 68.f});
            // Thin accent hairline separating time and date
            brush->SetColor(toD2D(hw::ui::withAlpha(tkc.accent, 0.75f)));
            dcRt->FillRoundedRectangle(D2D1::RoundedRect({dw - 96.f, 70.f, dw - 12.f, 72.5f}, 1.25f, 1.25f), brush.p);
            drawText(g_date, 14.5f, false, tkc.fgPrimary, {8.f, 76.f, dw - 12.f, dh - 6.f});

            dcRt->EndDraw();
        }
    }

    POINT         ptSrc{0, 0};
    SIZE          sz{w, h};
    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    UpdateLayeredWindow(hwnd, screen, nullptr, &sz, memDC, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(memDC, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screen);
}

LRESULT CALLBACK clockWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            updateTransparentClock(hwnd);
            return 0;
        }
        case WM_NCHITTEST: return HTTRANSPARENT;
        default: break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// The welcome panel and the desktop clock are two faces of the same shell:
// only one is visible at a time. The clock appears when the panel is hidden,
// so an empty desktop is never just a wallpaper.
void focusShellReliably() {
    if (!g_window)
        return;
    const HWND  curFg   = GetForegroundWindow();
    const DWORD curTid  = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
    const DWORD selfTid = GetCurrentThreadId();
    bool        attached = false;
    if (curTid && curTid != selfTid)
        attached = AttachThreadInput(selfTid, curTid, TRUE) != FALSE;

    BringWindowToTop(g_window);
    SetForegroundWindow(g_window);
    SetFocus(g_window);

    if (attached)
        AttachThreadInput(selfTid, curTid, FALSE);

    g_caretOn = true;
}

void setShellShown(bool shown) {
    if (shown && !IsWindowVisible(g_window)) {
        g_gui.setAnim(kShowAnim, 0.f);
        InvalidateRect(g_window, nullptr, FALSE);
    }
    ShowWindow(g_window, shown ? SW_SHOW : SW_HIDE);
    if (shown)
        focusShellReliably();
    if (g_clockWindow)
        ShowWindow(g_clockWindow, shown ? SW_HIDE : SW_SHOWNOACTIVATE);
    g_guide.setVisible(!shown);
}

void refreshClock() {
    SYSTEMTIME time{};
    GetLocalTime(&time);

    char buffer[8]{};
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", static_cast<int>(time.wHour), static_cast<int>(time.wMinute));

    // Format date using the system locale (avoids MinGW's narrow %s trap in swprintf).
    wchar_t dateBuf[128]{};
    std::wstring date;
    if (GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_LONGDATE, &time, nullptr, dateBuf, static_cast<int>(std::size(dateBuf)), nullptr) > 0) {
        date = dateBuf;
        if (!date.empty())
            date[0] = static_cast<wchar_t>(std::towupper(date[0]));
    } else {
        static const wchar_t* const kWeekdays[] = {L"Domingo", L"Lunes", L"Martes", L"Mi\u00e9rcoles", L"Jueves", L"Viernes", L"S\u00e1bado"};
        static const wchar_t* const kMonths[]   = {L"enero", L"febrero", L"marzo", L"abril", L"mayo", L"junio",
                                                  L"julio", L"agosto", L"septiembre", L"octubre", L"noviembre", L"diciembre"};
        date = std::wstring(kWeekdays[time.wDayOfWeek]) + L", " + std::to_wstring(time.wDay) + L" de " +
               kMonths[time.wMonth - 1] + L" de " + std::to_wstring(time.wYear);
    }

    bool clockChanged = false;
    if (g_clock != buffer) {
        g_clock = buffer;
        invalidateHeader();
        clockChanged = true;
    }

    if (g_date != date) {
        g_date = date;
        clockChanged = true;
    }

    if (clockChanged && g_clockWindow)
        updateTransparentClock(g_clockWindow);
}

void welcome() {
    logf(LogKind::Ok, "hyprwin shell %s", narrow(kVersion).c_str());
    log(LogKind::Info, "this panel owns the desktop while Hyprwin runs");
    log(LogKind::Info, "");
    log(LogKind::Info, "  help                    every command, with arguments");
    log(LogKind::Info, "  status                  core, layout, workspace, gaps, bar, surface");
    log(LogKind::Info, "  layout master           dwindle | master | monocle");
    log(LogKind::Info, "  theme nord              tokyonight catppuccin gruvbox dracula nord everforest");
    log(LogKind::Info, "  view taskbar on         hide the Windows taskbar for as long as Hyprwin runs");
    log(LogKind::Info, "  view desktop on         hide the desktop icons the same way");
    log(LogKind::Info, "  quit                    stop Hyprwin and restore the desktop");
    log(LogKind::Info, "");
    log(LogKind::Info, "  the SYSTEM / LAYOUT / THEME / WIDGETS / VIEW menus above show the same");
    log(LogKind::Info, "  values; Esc hides this panel, Ctrl+Alt+S brings it back.");
    log(LogKind::Info, "");
}

// ---------------------------------------------------------------- input

bool inside(const RECT& rect, POINT point) {
    return point.x >= rect.left && point.x < rect.right && point.y >= rect.top && point.y < rect.bottom;
}

int rowAt(POINT point) {
    const Panel             panel = computePanel(clientRect());
    const std::vector<Row>  rows  = buildRows();
    const std::vector<RECT> rects = rowRects(panel, rows.size());

    for (std::size_t i = 0; i < rects.size(); ++i) {
        if (inside(rects[i], point))
            return static_cast<int>(i);
    }
    return -1;
}

int chipAt(POINT point) {
    const std::vector<RECT> rects = chipRects(computePanel(clientRect()));
    for (std::size_t i = 0; i < rects.size(); ++i) {
        if (inside(rects[i], point))
            return static_cast<int>(i);
    }
    return -1;
}

RECT closeRect() {
    const RECT client = clientRect();
    return {client.right - px(44), 0, client.right, px(kHeaderHeight)};
}

void selectSection(int index) {
    if (index < 0 || index >= static_cast<int>(kSections.size()))
        return;

    g_section  = kSections[static_cast<std::size_t>(index)];
    g_selected = 0;
    g_hoverRow = -1;
    if (g_section == Section::Settings)
        g_settingsPanel.load(true);
    invalidate();
}

void selectSectionValue(Section section) {
    for (std::size_t i = 0; i < kSections.size(); ++i) {
        if (kSections[i] == section) {
            selectSection(static_cast<int>(i));
            return;
        }
    }
}

void activate(int index, int delta) {
    const std::vector<Row> rows = buildRows();
    if (index < 0 || index >= static_cast<int>(rows.size()))
        return;

    g_selected = index;
    runAction(rows[static_cast<std::size_t>(index)].action, delta);
    invalidate();
}

void click(POINT point) {
    if (inside(closeRect(), point)) {
        // The shell owns the screen: hiding is not quitting. Ctrl+Alt+S or
        // the tray bring it back, `quit` is the only way out.
        setShellShown(false);
        return;
    }

    if (const int chip = chipAt(point); chip >= 0) {
        selectSection(chip);
        return;
    }

    const Panel panel = computePanel(clientRect());
    if (isConsoleLike(g_section) || !inside(panel.body, point))
        return;

    const int index = rowAt(point);
    if (index < 0)
        return;

    const std::vector<Row> rows = buildRows();
    const Row&             item = rows[static_cast<std::size_t>(index)];
    g_selected                  = index;

    if (item.kind == RowKind::Stepper || item.kind == RowKind::Choice) {
        const Control control = controlOf(rowRects(panel, rows.size())[static_cast<std::size_t>(index)]);
        int           delta   = 0;
        if (inside(control.left, point))
            delta = -1;
        else if (inside(control.right, point))
            delta = 1;

        activate(index, delta);
        return;
    }

    activate(index, 0);
}

void keyDown(WPARAM key) {
    const bool control = (GetKeyState(VK_CONTROL) & 0x8000) != 0;

    if (control) {
        if (key == 'L') {
            g_log.clear();
            g_scroll = 0;
            invalidate();
            return;
        }
        if (key == 'C') {
            g_input.clear();
            g_caret = 0;
            invalidateInput();
            return;
        }
    }

    const bool menu     = !isConsoleLike(g_section);
    const int  rowCount = static_cast<int>(buildRows().size());

    if (menu) {
        switch (key) {
            case VK_UP: g_selected = std::max(0, g_selected - 1); invalidate(); return;
            case VK_DOWN: g_selected = std::min(std::max(0, rowCount - 1), g_selected + 1); invalidate(); return;
            case VK_LEFT: activate(g_selected, -1); return;
            case VK_RIGHT: activate(g_selected, +1); return;
            case VK_RETURN: activate(g_selected, 0); return;
            case VK_TAB: selectSectionValue(Section::Console); return;
            default: break;
        }
    }

    switch (key) {
        case VK_ESCAPE:
            if (g_section == Section::Settings || g_input.empty()) {
                setShellShown(false);
            } else {
                g_input.clear();
                g_caret = 0;
                invalidateInput();
            }
            return;
        case VK_RETURN: exec(g_input); g_input.clear(); g_caret = 0; g_historyPos = g_history.size(); invalidate(); return;
        case VK_BACK:
            if (g_caret > 0) {
                g_input.erase(g_caret - 1, 1);
                --g_caret;
                invalidateInput();
            }
            return;
        case VK_DELETE:
            if (g_caret < g_input.size()) {
                g_input.erase(g_caret, 1);
                invalidateInput();
            }
            return;
        case VK_LEFT: g_caret = g_caret > 0 ? g_caret - 1 : 0; invalidateInput(); return;
        case VK_RIGHT: g_caret = std::min(g_input.size(), g_caret + 1); invalidateInput(); return;
        case VK_HOME: g_caret = 0; invalidateInput(); return;
        case VK_END: g_caret = g_input.size(); invalidateInput(); return;
        case VK_TAB: complete(); invalidateInput(); return;
        case VK_UP:
            if (!g_history.empty() && g_historyPos > 0) {
                --g_historyPos;
                g_input  = g_history[g_historyPos];
                g_caret  = g_input.size();
                invalidateInput();
            }
            return;
        case VK_DOWN:
            if (!g_history.empty() && g_historyPos < g_history.size()) {
                ++g_historyPos;
                g_input = g_historyPos < g_history.size() ? g_history[g_historyPos] : std::wstring();
                g_caret = g_input.size();
                invalidateInput();
            }
            return;
        case VK_PRIOR: g_scroll += 8; invalidate(); return;
        case VK_NEXT: g_scroll -= 8; invalidate(); return;
        default: break;
    }
}

void charInput(WPARAM value) {
    if (value < 32 || value >= 0x7F)
        return;

    // Typing in a menu section jumps to the console with the character typed,
    // so the panel is always reachable from the keyboard.
    if (!isConsoleLike(g_section)) {
        selectSectionValue(Section::Console);
        g_input.clear();
        g_caret = 0;
    }

    g_input.insert(g_input.begin() + static_cast<std::ptrdiff_t>(g_caret), static_cast<wchar_t>(value));
    ++g_caret;
    invalidateInput();
}

// ------------------------------------------------------------ window proc

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE:
            if (!g_gui.init(hwnd))
                return -1;
            {
                BOOL animations = TRUE;
                SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
                g_gui.reduceMotion = !animations;
            }
            SetTimer(hwnd, kTimerId, kTimerMs, nullptr);
            g_config = hw::loadConfig(L"hyprwin.conf");
            applyTheme();
            refreshCore();
            scanWidgets();
            refreshClock();
            welcome();
            return 0;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paint(hwnd); return 0;
        case WM_SIZE:
            g_gui.resize();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            g_dpi = HIWORD(wParam);
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            invalidate();
            return 0;
        }
        case WM_TIMER:
            if (wParam == kAnimTimerId) {
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam != kTimerId)
                break;
            if (IsWindowVisible(hwnd)) {
                g_caretOn = !g_caretOn;
                invalidateInput();
            }
            refreshClock();
            if (++g_ticks % kRefreshTicks == 0)
                refreshCore();

            if (IsWindowVisible(hwnd) && GetForegroundWindow() == hwnd && GetFocus() != hwnd)
                SetFocus(hwnd);

            // Activation can fail when the panel was summoned programmatically;
            // after a short grace, hide if another application owns the
            // foreground. The welcome surface must never sit over real work.
            if (IsWindowVisible(hwnd) && g_ticks - g_shownTick > 3) {
                const HWND foreground = GetForegroundWindow();
                DWORD      processId  = 0;
                if (foreground)
                    GetWindowThreadProcessId(foreground, &processId);
                if (processId != 0 && processId != GetCurrentProcessId())
                    setShellShown(false);
            }
            return 0;
        case WM_MOUSEMOVE: {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            g_gui.mx = dip(point.x);
            g_gui.my = dip(point.y);
            const int   chip  = chipAt(point);
            const int   row   = (isConsoleLike(g_section) || g_section == Section::Settings) ? -1 : rowAt(point);
            const bool  close = inside(closeRect(), point);

            if (g_section == Section::Settings || chip != g_hoverChip || row != g_hoverRow || close != g_hoverClose) {
                g_hoverChip  = chip;
                g_hoverRow   = row;
                g_hoverClose = close;
                invalidate();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            g_caretOn = true;
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            g_gui.mx = dip(point.x);
            g_gui.my = dip(point.y);
            if (g_section == Section::Settings && chipAt(point) < 0 && !inside(closeRect(), point)) {
                SetCapture(hwnd);
                g_gui.down = g_gui.downEdge = true;
                invalidate();
                return 0;
            }
            click(point);
            invalidateInput();
            return 0;
        }
        case WM_LBUTTONUP: {
            if (g_gui.down) {
                ReleaseCapture();
                g_gui.mx   = dip(GET_X_LPARAM(lParam));
                g_gui.my   = dip(GET_Y_LPARAM(lParam));
                g_gui.down = false;
                invalidate();
                return 0;
            }
            return 0;
        }
        case WM_MOUSEWHEEL:
            if (g_section != Section::Console)
                return 0;
            g_scroll -= GET_WHEEL_DELTA_WPARAM(wParam) / WHEEL_DELTA * 3;
            invalidate();
            return 0;
        case WM_KEYDOWN: keyDown(wParam); return 0;
        case WM_CHAR: charInput(wParam); return 0;
        case WM_NCCALCSIZE:
            if (wParam)
                return 0;
            break;
        case WM_NCHITTEST: {
            const LRESULT hit = DefWindowProcW(hwnd, message, wParam, lParam);
            if (hit == HTCLIENT) {
                const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (inside(closeRect(), point))
                    return HTCLIENT; // the close button lives in the header
                if (point.y >= 0 && point.y < px(kHeaderHeight))
                    return HTCAPTION; // drag the panel by its header
            }
            return hit;
        }
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            info->ptMinTrackSize.x = px(760);
            info->ptMinTrackSize.y = px(480);
            return 0;
        }
        case WM_ACTIVATE:
            if (LOWORD(wParam) == WA_ACTIVE || LOWORD(wParam) == WA_CLICKACTIVE) {
                g_wasActive = true;
                g_shownTick = g_ticks;
                SetFocus(hwnd);
                g_caretOn = true;
                invalidateInput();
            } else if (LOWORD(wParam) == WA_INACTIVE && g_wasActive) {
                // Welcome surface, not an overlay: when another application
                // takes focus it gets out of the way. In-process windows
                // (menus, common dialogs) keep it visible.
                const HWND foreground = GetForegroundWindow();
                DWORD      processId  = 0;
                if (foreground)
                    GetWindowThreadProcessId(foreground, &processId);
                if (processId != GetCurrentProcessId())
                    setShellShown(false);
            }
            return 0;
        case kMsgSummon:
            g_shownTick = g_ticks;
            setShellShown(true);
            focusShellReliably();
            return 0;
        case kMsgOpenSearch:
            g_search.toggle();
            return 0;
        case WM_CLOSE:
            setShellShown(false);
            return 0;
        case WM_HOTKEY:
            if (wParam == kHotKeySearchWin || wParam == kHotKeySearchAlt) {
                g_search.toggle();
                return 0;
            }
            if (wParam == kHotKeyDesktop) {
                g_files.toggle();
                return 0;
            }
            break;
        case WM_DISPLAYCHANGE:
            g_gui.resetTarget();
            g_clockGui.resetTarget();
            g_search.hide();
            g_files.hide();
            if (g_clockWindow)
                updateTransparentClock(g_clockWindow);
            invalidate();
            return 0;
        case WM_DESTROY:
            UnregisterHotKey(hwnd, kHotKeySearchWin);
            UnregisterHotKey(hwnd, kHotKeySearchAlt);
            UnregisterHotKey(hwnd, kHotKeyDesktop);
            g_search.destroy();
            g_files.destroy();
            g_guide.destroy();
            KillTimer(hwnd, kTimerId);
            if (g_clockWindow)
                DestroyWindow(g_clockWindow);
            g_clockWindow = nullptr;
            PostQuitMessage(0);
            return 0;
        default: break;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// FindWindowW does not reliably see this tool window, so a second launch
// enumerates: without it, Ctrl+Alt+S could silently do nothing while a shell
// is already running.
BOOL CALLBACK enumShellProc(HWND hwnd, LPARAM data) {
    auto& target = *reinterpret_cast<HWND*>(data);

    wchar_t className[64]{};
    if (GetClassNameW(hwnd, className, std::size(className)) != 0 && lstrcmpW(className, kWindowClass) == 0)
        target = hwnd;

    return target == nullptr;
}

HWND findShellWindow() {
    HWND target = nullptr;
    EnumWindows(enumShellProc, reinterpret_cast<LPARAM>(&target));
    return target;
}

}

// ------------------------------------------------------------------ main

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // One shell at a time: a second launch just summons the running one.
    const HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND existing = findShellWindow()) {
            PostMessageW(existing, kMsgSummon, 0, 0);
        }
        CloseHandle(mutex);
        return 0;
    }

    WNDCLASSEXW windowClass{};
    windowClass.cbSize        = sizeof(windowClass);
    windowClass.lpfnWndProc   = windowProc;
    windowClass.hInstance     = instance;
    windowClass.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&windowClass))
        return 1;

    POINT cursor{};
    GetCursorPos(&cursor);
    const HMONITOR monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO    info{};
    info.cbSize = sizeof(info);
    GetMonitorInfoW(monitor, &info);

    const RECT work = info.rcWork;

    // The panel is sized in logical pixels, so measure the target monitor
    // first and only then decide how big it should be.
    const auto measure = [&work]() {
        const int minW = px(780);
        const int minH = px(520);
        const int maxW = std::max(minW, static_cast<int>(work.right - work.left - px(48)));
        const int maxH = std::max(minH, static_cast<int>(work.bottom - work.top - px(48)));
        return std::pair<int, int>{std::clamp(MulDiv(work.right - work.left, 62, 100), minW, maxW),
                                   std::clamp(MulDiv(work.bottom - work.top, 72, 100), minH, maxH)};
    };

    auto [width, height] = measure();
    g_window =
        CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClass, L"Hyprwin Shell", WS_POPUP | WS_THICKFRAME,
                        work.left + ((work.right - work.left) - width) / 2, work.top + ((work.bottom - work.top) - height) / 2, width,
                        height, nullptr, nullptr, instance, nullptr);
    if (!g_window)
        return 1;
    applyShellDwmFrame();

    // The window may sit on a monitor whose DPI differs from the system one;
    // re-measure once the real DPI is known.
    if (const UINT dpi = GetDpiForWindow(g_window); dpi > 0 && dpi != static_cast<UINT>(g_dpi)) {
        g_dpi = static_cast<int>(dpi);
        std::tie(width, height) = measure();
        SetWindowPos(g_window, nullptr, work.left + ((work.right - work.left) - width) / 2,
                     work.top + ((work.bottom - work.top) - height) / 2, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // Desktop clock: the other face of the shell. It sits at the bottom of the
    // desktop, never takes focus and is click-through, and is shown only when
    // the welcome panel is hidden.
    WNDCLASSEXW clockClass{};
    clockClass.cbSize        = sizeof(clockClass);
    clockClass.lpfnWndProc   = clockWindowProc;
    clockClass.hInstance     = instance;
    clockClass.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    clockClass.lpszClassName = kClockClass;
    if (RegisterClassExW(&clockClass)) {
        const int clockWidth  = px(430);
        const int clockHeight = px(114);
        g_clockWindow = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, kClockClass,
                                        L"Hyprwin Clock", WS_POPUP, work.right - clockWidth - px(28),
                                        work.bottom - clockHeight - px(24), clockWidth, clockHeight, nullptr, nullptr, instance, nullptr);
        if (g_clockWindow) {
            g_clockGui.reduceMotion = g_gui.reduceMotion;
            if (!g_clockGui.init(g_clockWindow)) {
                DestroyWindow(g_clockWindow);
                g_clockWindow = nullptr;
            }
        }
        if (g_clockWindow) {
            // Behind every normal window: it decorates the bare desktop only.
            SetWindowPos(g_clockWindow, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            updateTransparentClock(g_clockWindow);
        }
    }

    // Shared SettingsPanel callback: keep shell theme, search overlay and clock in sync.
    g_settingsPanel.onConfigChanged = [](const hw::Config& cfg) {
        g_config = cfg;
        applyTheme();
        invalidate();
    };
    g_settingsPanel.load(true);

    // Spotlight-style search overlay: open windows, apps, and files.
    // Try Win+Space first; also register Ctrl+Alt+Space in case Windows reserves Win+Space.
    g_search.create(instance);
    g_search.setTheme(g_theme);
    g_search.setReduceMotion(g_gui.reduceMotion);
    RegisterHotKey(g_window, kHotKeySearchWin, MOD_WIN | MOD_NOREPEAT, VK_SPACE);
    RegisterHotKey(g_window, kHotKeySearchAlt, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_SPACE);

    // Floating Desktop icons & Mini File Explorer (Ctrl+Alt+D).
    g_files.create(instance);
    g_files.setTheme(g_theme);
    g_files.setReduceMotion(g_gui.reduceMotion);
    RegisterHotKey(g_window, kHotKeyDesktop, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'D');

    // Compact semi-transparent shortcuts guide card (bottom-left on bare desktop).
    g_guide.onDontShowAgain = []() {
        g_config.shellShowGuide = false;
        writeKeys({{"shell:show_guide", "false"}});
    };
    g_guide.create(instance, work);
    g_guide.setTheme(g_theme);
    g_guide.setEnabled(g_config.shellShowGuide);

    // Start quietly on the desktop (clock + optional guide card); the full
    // shell only opens when explicitly summoned via Ctrl+Alt+S or Settings.
    setShellShown(false);

    // The core publishes every state change through the shared API, so the
    // shell reacts instantly instead of waiting for its 2 s poll. The timer
    // stays as a fallback for when the API is unavailable.
    hyprwin_client_connect();
    HANDLE      apiEvent = static_cast<HANDLE>(hyprwin_client_event());
    const DWORD apiEventCount = apiEvent ? 1 : 0;

    MSG message{};
    for (;;) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(apiEventCount, &apiEvent, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (apiEventCount && wait == WAIT_OBJECT_0) {
            refreshCore();
            continue;
        }

        if (wait != WAIT_OBJECT_0 + apiEventCount)
            break;

        bool quit = false;
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit = true;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }

        if (quit)
            break;
    }

    hyprwin_client_disconnect();

    if (mutex)
        CloseHandle(mutex);

    return static_cast<int>(message.wParam);
}




