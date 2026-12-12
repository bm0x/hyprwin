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
// Painted by hand with GDI into one double-buffered bitmap: no WebView2, no
// extra runtime, one small process that wakes up twice a second.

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
constexpr wchar_t kVersion[]     = L"0.2.0";
// Another process summoned the running shell (second launch, tray, hotkey).
constexpr UINT kMsgSummon = WM_APP + 1;

constexpr UINT    kTimerId      = 1;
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

enum class Section : int { Welcome = 0, Console, System, Layout, Theme, Widgets, View };

constexpr std::array<Section, 7> kSections = {Section::Welcome, Section::Console, Section::System, Section::Layout,
                                              Section::Theme,   Section::Widgets, Section::View};
constexpr std::array<const wchar_t*, 7> kSectionNames = {L"WELCOME", L"CONSOLE", L"SYSTEM", L"LAYOUT", L"THEME", L"WIDGETS", L"VIEW"};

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

HFONT g_font      = nullptr;
HFONT g_fontBold  = nullptr;
HFONT g_fontBrand = nullptr;
HFONT g_fontClock = nullptr;
int   g_dpi       = 96;

std::map<COLORREF, HBRUSH> g_brushes;
std::map<COLORREF, HPEN>   g_pens;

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

COLORREF toColor(std::uint32_t color) {
    return RGB(static_cast<int>((color >> 16) & 0xFF), static_cast<int>((color >> 8) & 0xFF), static_cast<int>(color & 0xFF));
}

COLORREF mix(COLORREF a, COLORREF b, double t) {
    const auto channel = [a, b, t](int shift) -> DWORD {
        const double v = static_cast<double>((a >> shift) & 0xFF) * (1.0 - t) + static_cast<double>((b >> shift) & 0xFF) * t;
        return static_cast<DWORD>(std::clamp(static_cast<int>(v + 0.5), 0, 255)) << shift;
    };
    return channel(0) | channel(8) | channel(16);
}

COLORREF themeBg() { return toColor(g_theme.bg); }
COLORREF themeFg() { return toColor(g_theme.fg); }
COLORREF themeAccent() { return toColor(g_theme.accent); }

// ------------------------------------------------------------------ gdi

int px(int logical) {
    return MulDiv(logical, g_dpi, 96);
}

HBRUSH brushFor(COLORREF color) {
    if (const auto found = g_brushes.find(color); found != g_brushes.end())
        return found->second;

    const HBRUSH brush = CreateSolidBrush(color);
    g_brushes.emplace(color, brush);
    return brush;
}

HPEN penFor(COLORREF color) {
    if (const auto found = g_pens.find(color); found != g_pens.end())
        return found->second;

    const HPEN pen = CreatePen(PS_SOLID, 1, color);
    g_pens.emplace(color, pen);
    return pen;
}

void fill(HDC dc, const RECT& rect, COLORREF color) {
    FillRect(dc, &rect, brushFor(color));
}

void box(HDC dc, const RECT& rect, COLORREF color) {
    const HGDIOBJ previousPen   = SelectObject(dc, penFor(color));
    const HGDIOBJ previousBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, rect.left, rect.top, rect.right, rect.bottom);
    SelectObject(dc, previousBrush);
    SelectObject(dc, previousPen);
}

void rounded(HDC dc, const RECT& rect, COLORREF background, COLORREF border, int radius) {
    const HGDIOBJ previousBrush = SelectObject(dc, brushFor(background));
    const HGDIOBJ previousPen   = SelectObject(dc, penFor(border));
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius, radius);
    SelectObject(dc, previousPen);
    SelectObject(dc, previousBrush);
}

void text(HDC dc, const RECT& rect, const std::wstring& value, COLORREF color, HFONT font, UINT flags = DT_LEFT) {
    if (value.empty())
        return;

    const HGDIOBJ previousFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);

    RECT area = rect;
    DrawTextW(dc, value.c_str(), -1, &area, DT_SINGLELINE | DT_NOPREFIX | DT_VCENTER | flags);
    SelectObject(dc, previousFont);
}

int textWidth(HDC dc, const std::wstring& value, HFONT font) {
    if (value.empty())
        return 0;

    const HGDIOBJ previousFont = SelectObject(dc, font);
    SIZE          size{};
    GetTextExtentPoint32W(dc, value.c_str(), static_cast<int>(value.size()), &size);
    SelectObject(dc, previousFont);
    return size.cx;
}

// Monospace metrics are uniform, so a sample of ten M's is an exact cell size.
int cellWidth(HDC dc, HFONT font) {
    const HGDIOBJ previousFont = SelectObject(dc, font);
    SIZE          size{};
    GetTextExtentPoint32W(dc, L"MMMMMMMMMM", 10, &size);
    SelectObject(dc, previousFont);
    return std::max(1, static_cast<int>(size.cx) / 10);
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

void applyTheme() {
    g_theme = g_config.theme;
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
        case Section::System:
            rows.push_back({RowKind::Info, "Core", g_core.online ? "online " + g_core.version : "offline", A_NONE});
            rows.push_back({RowKind::Toggle, "Tiling", g_core.tiling ? "ON" : "OFF", A_TILING});
            rows.push_back({RowKind::Action, "Reload config", "Reload", A_RELOAD});
            rows.push_back({RowKind::Action, "Open hyprwin.conf", "Open", A_OPEN_CONFIG});
            rows.push_back({RowKind::Action, "Open settings panel (fallback)", "Open", A_OPEN_SETTINGS});
            rows.push_back({RowKind::Action, "Quit Hyprwin", "Quit", A_QUIT});
            break;
        case Section::Layout:
            rows.push_back({RowKind::Choice, "Layout", g_core.layout, A_LAYOUT});
            rows.push_back({RowKind::Stepper, "Gaps in", std::to_string(g_core.gapsIn), A_GAPS_IN});
            rows.push_back({RowKind::Stepper, "Gaps out", std::to_string(g_core.gapsOut), A_GAPS_OUT});
            rows.push_back({RowKind::Stepper, "Master ratio", ratioText(g_core.mfact), A_MFACT});
            rows.push_back({RowKind::Stepper, "Master count", std::to_string(g_core.mcount), A_MCOUNT});
            rows.push_back({RowKind::Stepper, "Workspace", std::to_string(g_core.workspace), A_WORKSPACE});
            break;
        case Section::Theme:
            rows.push_back({RowKind::Choice, "Preset", presetName(), A_PRESET});
            rows.push_back({RowKind::Action, "Background", hw::formatColor(g_theme.bg), A_COLOR_BG});
            rows.push_back({RowKind::Action, "Foreground", hw::formatColor(g_theme.fg), A_COLOR_FG});
            rows.push_back({RowKind::Action, "Accent", hw::formatColor(g_theme.accent), A_COLOR_ACCENT});
            rows.push_back({RowKind::Action, "Bar background", hw::formatColor(g_theme.barBg), A_COLOR_BAR_BG});
            rows.push_back({RowKind::Action, "Bar foreground", hw::formatColor(g_theme.barFg), A_COLOR_BAR_FG});
            rows.push_back({RowKind::Action, "Bar active", hw::formatColor(g_theme.barActive), A_COLOR_BAR_ACTIVE});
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
        selectSectionValue(Section::System);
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

std::vector<RECT> chipRects(HDC dc, const Panel& panel) {
    std::vector<RECT> rects;
    int               x      = px(kPad);
    const int         top    = panel.chips.top + px(6);
    const int         bottom = top + px(kChipHeight);

    for (std::size_t i = 0; i < kSections.size(); ++i) {
        const int width = textWidth(dc, kSectionNames[i], g_fontBold) + px(28);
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

void paintControl(HDC dc, const RECT& row, const Row& item, bool selected) {
    const Control control = controlOf(row);
    const int     midY    = (row.top + row.bottom) / 2;

    switch (item.kind) {
        case RowKind::Info:
            text(dc, control.full, widen(item.value), mix(themeBg(), themeFg(), 0.5), g_font, DT_RIGHT);
            break;
        case RowKind::Toggle: {
            const bool     on     = item.value == "ON";
            const int      x      = control.full.right - px(74);
            const COLORREF track  = on ? themeAccent() : mix(themeBg(), themeFg(), 0.2);
            const COLORREF border = on ? themeAccent() : mix(themeBg(), themeFg(), 0.35);

            rounded(dc, {x, midY - px(8), x + px(26), midY + px(8)}, track, border, px(8));
            const int knob = on ? x + px(13) : x + px(4);
            fill(dc, {knob, midY - px(5), knob + px(10), midY + px(5)}, on ? themeBg() : mix(themeBg(), themeFg(), 0.6));

            text(dc, {x - px(52), row.top, x - px(8), row.bottom}, widen(item.value),
                 on ? themeAccent() : mix(themeBg(), themeFg(), 0.55), g_fontBold, DT_RIGHT);
            break;
        }
        case RowKind::Stepper: {
            const COLORREF border  = selected ? themeAccent() : mix(themeBg(), themeFg(), 0.28);
            const COLORREF surface = mix(themeBg(), themeFg(), 0.08);

            rounded(dc, control.left, surface, border, px(5));
            rounded(dc, control.right, surface, border, px(5));
            text(dc, control.left, L"\x2212", themeFg(), g_fontBold, DT_CENTER);
            text(dc, control.right, L"+", themeFg(), g_fontBold, DT_CENTER);

            text(dc, {control.left.right, row.top, control.right.left, row.bottom}, widen(item.value), themeFg(), g_font, DT_CENTER);
            break;
        }
        case RowKind::Choice: {
            const COLORREF arrow = selected ? themeAccent() : mix(themeBg(), themeFg(), 0.6);

            text(dc, {control.full.left, row.top, control.full.left + px(22), row.bottom}, L"\x2039", arrow, g_fontBold, DT_CENTER);
            text(dc, {control.full.right - px(22), row.top, control.full.right, row.bottom}, L"\x203A", arrow, g_fontBold, DT_CENTER);
            text(dc, {control.full.left + px(22), row.top, control.full.right - px(22), row.bottom}, widen(item.value), themeFg(),
                 g_font, DT_CENTER);
            break;
        }
        case RowKind::Action: {
            const std::wstring label = widen(item.value.empty() ? "Enter" : item.value);
            const int          width = textWidth(dc, label, g_font) + px(26);
            const RECT         button{control.full.right - width, row.top + px(4), control.full.right, row.bottom - px(4)};

            rounded(dc, button, selected ? themeAccent() : mix(themeBg(), themeFg(), 0.1),
                    selected ? themeAccent() : mix(themeBg(), themeFg(), 0.32), px(5));
            text(dc, button, label, selected ? themeBg() : mix(themeBg(), themeFg(), 0.8), g_font, DT_CENTER);
            break;
        }
    }
}

void paintHeader(HDC dc, const RECT& client, const Panel& panel) {
    const int pad = px(kPad);

    fill(dc, panel.header, mix(themeBg(), themeFg(), 0.05));
    fill(dc, {0, panel.header.bottom - px(2), client.right, panel.header.bottom}, themeAccent());

    text(dc, {pad, 0, pad + px(220), panel.header.bottom}, L"HYPRWIN//SHELL", themeFg(), g_fontBrand);
    text(dc, {pad + px(158), 0, pad + px(260), panel.header.bottom}, L"v" + std::wstring(kVersion),
         mix(themeBg(), themeFg(), 0.5), g_font);

    // Status cluster, right to left: clock, workspace, layout, core state.
    int x = client.right - px(56);

    const auto drawRight = [&](const std::wstring& value, HFONT font, COLORREF color, int gap) {
        const int width = textWidth(dc, value, font);
        text(dc, {x - width, 0, x, panel.header.bottom}, value, color, font, DT_RIGHT);
        x -= width + px(gap);
    };

    if (!g_clock.empty())
        drawRight(widen(g_clock), g_font, mix(themeBg(), themeFg(), 0.65), 18);
    drawRight(L"ws " + std::to_wstring(g_core.workspace), g_font, mix(themeBg(), themeFg(), 0.65), 18);
    drawRight(widen(g_core.layout), g_fontBold, themeAccent(), 18);

    const std::wstring state = g_core.online ? L"core online" : L"core offline";
    const int          width = textWidth(dc, state, g_font);
    const int          dotX  = x - width - px(14);
    fill(dc, {dotX, (panel.header.bottom - px(10)) / 2, dotX + px(8), (panel.header.bottom + px(10)) / 2},
         g_core.online ? RGB(0x9E, 0xCE, 0x6A) : RGB(0xF7, 0x76, 0x8E));
    text(dc, {x - width, 0, x, panel.header.bottom}, state, mix(themeBg(), themeFg(), 0.65), g_font, DT_RIGHT);

    const RECT closeBox{client.right - px(44), 0, client.right, panel.header.bottom};
    if (g_hoverClose) {
        fill(dc, closeBox, mix(themeBg(), themeFg(), 0.14));
        const HGDIOBJ previousPen = SelectObject(dc, penFor(themeFg()));
        MoveToEx(dc, closeBox.left + px(17), px(17), nullptr);
        LineTo(dc, closeBox.right - px(17), panel.header.bottom - px(17));
        MoveToEx(dc, closeBox.right - px(17), px(17), nullptr);
        LineTo(dc, closeBox.left + px(17), panel.header.bottom - px(17));
        SelectObject(dc, previousPen);
    }
}

void paintChips(HDC dc, const Panel& panel) {
    const std::vector<RECT> rects = chipRects(dc, panel);

    for (std::size_t i = 0; i < rects.size(); ++i) {
        const bool active = kSections[i] == g_section;
        const bool hover  = static_cast<int>(i) == g_hoverChip;
        const RECT rect   = rects[i];

        const COLORREF background =
            active ? themeAccent() : hover ? mix(themeBg(), themeFg(), 0.16) : mix(themeBg(), themeFg(), 0.07);
        const COLORREF border = active ? themeAccent() : hover ? themeAccent() : mix(themeBg(), themeFg(), 0.24);
        const COLORREF label  = active ? themeBg() : hover ? themeFg() : mix(themeBg(), themeFg(), 0.62);

        rounded(dc, rect, background, border, px(6));
        text(dc, rect, kSectionNames[i], label, g_fontBold, DT_CENTER);
    }
}

// The landing surface: what the system is, what can be done and how to start.
// It is deliberately not a settings page: the menus above configure things,
// this page only explains them.
void paintWelcome(HDC dc, const Panel& panel) {
    const RECT area  = panel.body;
    const int  pad   = px(kPad);
    const int  left  = area.left + pad;
    const int  right = area.right - pad;

    int y = area.top + pad;

    text(dc, {left, y, right, y + px(44)}, L"HYPRWIN", themeAccent(), g_fontBrand);
    y += px(42);
    text(dc, {left, y, right, y + px(22)}, L"your desktop shell \x2014 windows, workspaces and settings in one place",
         mix(themeBg(), themeFg(), 0.7), g_font);
    y += px(30);

    const std::wstring status = g_core.online ? widen("core " + g_core.version + " online") : std::wstring(L"core offline \x2014 start hyprwin.exe");
    text(dc, {left, y, right, y + px(22)}, status, g_core.online ? RGB(0x9E, 0xCE, 0x6A) : RGB(0xF7, 0x76, 0x8E), g_font);
    y += px(26);

    const auto heading = [&](const wchar_t* label) {
        y += px(10);
        text(dc, {left, y, right, y + px(20)}, label, mix(themeBg(), themeFg(), 0.45), g_fontBold);
        y += px(24);
    };

    const auto line = [&](const wchar_t* key, const wchar_t* detail) {
        text(dc, {left, y, left + px(230), y + px(22)}, key, themeAccent(), g_fontBold);
        text(dc, {left + px(240), y, right, y + px(22)}, detail, mix(themeBg(), themeFg(), 0.78), g_font);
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
    text(dc, {left, y, right, y + px(22)}, L"type a command below, or open a menu above: SYSTEM, LAYOUT, THEME, WIDGETS, VIEW.",
         mix(themeBg(), themeFg(), 0.6), g_font);
}

void paintConsole(HDC dc, const Panel& panel) {
    const RECT area = panel.body;
    const int  pad  = px(kPad);

    const int columns = std::max(20, static_cast<int>(area.right - area.left - pad * 2) / cellWidth(dc, g_font));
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

        COLORREF color = mix(themeBg(), themeFg(), 0.72);
        switch (kind) {
            case LogKind::Ok: color = RGB(0x9E, 0xCE, 0x6A); break;
            case LogKind::Err: color = RGB(0xF7, 0x76, 0x8E); break;
            case LogKind::Cmd: color = themeAccent(); break;
            case LogKind::Info: color = mix(themeBg(), themeFg(), 0.7); break;
        }

        text(dc, {pad, y, area.right - pad, y + lineH}, value, color, g_font);
        y += lineH;
    }
}

void paintRows(HDC dc, const Panel& panel) {
    const std::vector<Row>  rows  = buildRows();
    const std::vector<RECT> rects = rowRects(panel, rows.size());

    // A hairline marks the column header area; the section itself is already
    // spelled out by the active chip.
    fill(dc, {px(kPad), panel.body.top + px(16), clientRect().right - px(kPad), panel.body.top + px(17)},
         mix(themeBg(), themeFg(), 0.18));

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const RECT rect = rects[i];
        if (rect.top >= panel.body.bottom)
            break;

        const bool selected = static_cast<int>(i) == g_selected;
        const bool hovered  = static_cast<int>(i) == g_hoverRow;

        if (selected)
            fill(dc, rect, mix(themeBg(), themeFg(), 0.1));
        else if (hovered)
            fill(dc, rect, mix(themeBg(), themeFg(), 0.05));

        if (selected)
            fill(dc, {rect.left, rect.top, rect.left + px(3), rect.bottom}, themeAccent());

        text(dc, {rect.left + px(14), rect.top, rect.right - px(kControlWidth) - px(20), rect.bottom}, widen(rows[i].label),
             selected ? themeFg() : mix(themeBg(), themeFg(), 0.8), g_font);

        paintControl(dc, rect, rows[i], selected);
    }
}

void paintInput(HDC dc, const Panel& panel) {
    const int pad = px(kPad);

    fill(dc, panel.input, mix(themeBg(), themeFg(), 0.05));
    fill(dc, {0, panel.input.top, clientRect().right, panel.input.top + px(1)}, mix(themeBg(), themeFg(), 0.24));

    text(dc, {pad, panel.input.top, pad + px(18), panel.input.bottom}, L">", themeAccent(), g_fontBold);

    const int textX = pad + px(22);
    text(dc, {textX, panel.input.top, clientRect().right - px(kPad), panel.input.bottom}, g_input, themeFg(), g_font);

    if (g_caretOn) {
        const int caretX = textX + textWidth(dc, g_input.substr(0, g_caret), g_font);
        const int midY    = (panel.input.top + panel.input.bottom) / 2;
        fill(dc, {caretX, midY - px(9), caretX + px(2), midY + px(9)}, themeAccent());
    }

    const std::wstring hint = L"Esc hide  \x2502  Ctrl+Alt+S show  \x2502  Tab completes";
    text(dc, {clientRect().right - px(kPad) - px(420), panel.input.top, clientRect().right - px(kPad), panel.input.bottom}, hint,
         mix(themeBg(), themeFg(), 0.45), g_font, DT_RIGHT);
}

void paint(HWND hwnd) {
    PAINTSTRUCT ps{};
    const HDC   dc = BeginPaint(hwnd, &ps);

    RECT client{};
    GetClientRect(hwnd, &client);
    if (client.right <= 0 || client.bottom <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    static HDC     memDc     = nullptr;
    static HBITMAP memBmp    = nullptr;
    static HGDIOBJ memOld    = nullptr;
    static int     memWidth  = 0;
    static int     memHeight = 0;

    if (!memDc || memWidth != client.right || memHeight != client.bottom) {
        if (memDc) {
            SelectObject(memDc, memOld);
            DeleteObject(memBmp);
            DeleteDC(memDc);
        }
        memDc      = CreateCompatibleDC(dc);
        memBmp     = CreateCompatibleBitmap(dc, client.right, client.bottom);
        memOld     = SelectObject(memDc, memBmp);
        memWidth   = client.right;
        memHeight  = client.bottom;
    }

    const Panel panel = computePanel(client);

    fill(memDc, client, themeBg());
    paintHeader(memDc, client, panel);
    paintChips(memDc, panel);

    const int saved = SaveDC(memDc);
    IntersectClipRect(memDc, panel.body.left, panel.body.top, panel.body.right, panel.body.bottom);
    if (g_section == Section::Welcome)
        paintWelcome(memDc, panel);
    else if (g_section == Section::Console)
        paintConsole(memDc, panel);
    else
        paintRows(memDc, panel);
    RestoreDC(memDc, saved);

    paintInput(memDc, panel);
    box(memDc, client, mix(themeBg(), themeFg(), 0.28));

    BitBlt(dc, 0, 0, client.right, client.bottom, memDc, 0, 0, SRCCOPY);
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

void paintClock(HWND hwnd) {
    PAINTSTRUCT ps{};
    const HDC   dc = BeginPaint(hwnd, &ps);

    RECT client{};
    GetClientRect(hwnd, &client);
    if (client.right <= 0 || client.bottom <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    const RECT card = {0, 0, client.right - 1, client.bottom - 1};
    rounded(dc, card, themeBg(), mix(themeBg(), themeFg(), 0.18), px(10));
    fill(dc, {px(1), px(16), px(4), client.bottom - px(16)}, themeAccent());

    text(dc, {px(20), px(10), client.right - px(14), px(62)}, widen(g_clock), themeFg(), g_fontClock);
    text(dc, {px(20), px(62), client.right - px(14), client.bottom - px(12)}, g_date, mix(themeBg(), themeFg(), 0.62), g_fontBold);

    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK clockWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: paintClock(hwnd); return 0;
        case WM_NCHITTEST: return HTTRANSPARENT;
        default: break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

// The welcome panel and the desktop clock are two faces of the same shell:
// only one is visible at a time. The clock appears when the panel is hidden,
// so an empty desktop is never just a wallpaper.
void setShellShown(bool shown) {
    ShowWindow(g_window, shown ? SW_SHOW : SW_HIDE);
    if (g_clockWindow)
        ShowWindow(g_clockWindow, shown ? SW_HIDE : SW_SHOWNOACTIVATE);
}

void refreshClock() {
    SYSTEMTIME time{};
    GetLocalTime(&time);

    char buffer[8]{};
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", static_cast<int>(time.wHour), static_cast<int>(time.wMinute));

    static const wchar_t* const kWeekdays[] = {L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday"};
    static const wchar_t* const kMonths[]   = {L"January", L"February", L"March",     L"April",   L"May",      L"June",
                                              L"July",    L"August",   L"September", L"October", L"November", L"December"};

    wchar_t date[64]{};
    std::swprintf(date, std::size(date), L"%s, %s %d", kWeekdays[time.wDayOfWeek], kMonths[time.wMonth - 1], static_cast<int>(time.wDay));

    if (g_clock != buffer) {
        g_clock = buffer;
        invalidateHeader();
    }

    if (g_date != date) {
        g_date = date;
        if (g_clockWindow)
            InvalidateRect(g_clockWindow, nullptr, FALSE);
    }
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

int chipAt(HDC dc, POINT point) {
    const std::vector<RECT> rects = chipRects(dc, computePanel(clientRect()));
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

void click(HDC dc, POINT point) {
    if (inside(closeRect(), point)) {
        // The shell owns the screen: hiding is not quitting. Ctrl+Alt+S or
        // the tray bring it back, `quit` is the only way out.
        setShellShown(false);
        return;
    }

    if (const int chip = chipAt(dc, point); chip >= 0) {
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
            if (g_input.empty()) {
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

void createFonts() {
    if (g_font)
        DeleteObject(g_font);
    if (g_fontBold)
        DeleteObject(g_fontBold);
    if (g_fontBrand)
        DeleteObject(g_fontBrand);
    if (g_fontClock)
        DeleteObject(g_fontClock);

    const int body  = px(15);
    const int brand = px(19);
    const int clock = px(42);

    g_font      = CreateFontW(-body, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
    g_fontBold  = CreateFontW(-body, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
    g_fontBrand = CreateFontW(-brand, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
    g_fontClock = CreateFontW(-clock, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Consolas");
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE:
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
        case WM_DPICHANGED: {
            g_dpi = HIWORD(wParam);
            createFonts();
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                         suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
            invalidate();
            return 0;
        }
        case WM_TIMER:
            if (wParam != kTimerId)
                break;
            g_caretOn = !g_caretOn;
            invalidateInput();
            refreshClock();
            if (++g_ticks % kRefreshTicks == 0)
                refreshCore();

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
            const HDC   dc    = GetDC(hwnd);
            const int   chip  = chipAt(dc, point);
            const int   row   = isConsoleLike(g_section) ? -1 : rowAt(point);
            const bool  close = inside(closeRect(), point);
            ReleaseDC(hwnd, dc);

            if (chip != g_hoverChip || row != g_hoverRow || close != g_hoverClose) {
                g_hoverChip  = chip;
                g_hoverRow   = row;
                g_hoverClose = close;
                invalidate();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const HDC   dc = GetDC(hwnd);
            click(dc, point);
            ReleaseDC(hwnd, dc);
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
            SetForegroundWindow(hwnd);
            return 0;
        case WM_CLOSE:
            setShellShown(false);
            return 0;
        case WM_DESTROY:
            KillTimer(hwnd, kTimerId);
            for (const auto& [color, brush] : g_brushes)
                DeleteObject(brush);
            for (const auto& [color, pen] : g_pens)
                DeleteObject(pen);
            g_brushes.clear();
            g_pens.clear();
            if (g_font)
                DeleteObject(g_font);
            if (g_fontBold)
                DeleteObject(g_fontBold);
            if (g_fontBrand)
                DeleteObject(g_fontBrand);
            if (g_fontClock)
                DeleteObject(g_fontClock);
            g_font = g_fontBold = g_fontBrand = g_fontClock = nullptr;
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

    // The window may sit on a monitor whose DPI differs from the system one;
    // re-measure once the real DPI is known.
    if (const UINT dpi = GetDpiForWindow(g_window); dpi > 0 && dpi != static_cast<UINT>(g_dpi)) {
        g_dpi = static_cast<int>(dpi);
        createFonts();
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
        const int clockWidth  = px(320);
        const int clockHeight = px(108);
        g_clockWindow = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, kClockClass, L"Hyprwin Clock",
                                        WS_POPUP, work.right - clockWidth - px(24), work.bottom - clockHeight - px(24), clockWidth,
                                        clockHeight, nullptr, nullptr, instance, nullptr);
        if (g_clockWindow) {
            // Behind every normal window: it decorates the bare desktop only.
            SetWindowPos(g_clockWindow, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            InvalidateRect(g_clockWindow, nullptr, FALSE);
        }
    }

    setShellShown(true);
    UpdateWindow(g_window);
    SetForegroundWindow(g_window);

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
