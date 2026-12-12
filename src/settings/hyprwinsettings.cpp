// hyprwin-settings — the options panel.
//
// A thin frontend like the bar: runtime options (gaps, tiling, layout,
// master, workspace) are written over the IPC pipe, while file-owned options
// (bar geometry, theme) are written into hyprwin.conf through
// updateConfigKeys, which preserves comments and unknown keys. The core
// picks the file up on its own reload poll.

#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <commdlg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "core/Config.hpp"
#include "ipc/IpcClient.hpp"

#ifdef _MSC_VER
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")
#endif

namespace {

constexpr wchar_t kWindowClass[] = L"HyprwinSettingsWindow";
constexpr UINT    kRefreshTimer  = 1;
constexpr UINT    kRefreshMs     = 1000;

enum ControlId : int {
    ID_TILING = 100,
    ID_LAYOUT,
    ID_WORKSPACE,
    ID_GAPS_IN,
    ID_GAPS_OUT,
    ID_MFACT,
    ID_MFACT_LABEL,
    ID_MCOUNT,
    ID_BAR_ENABLED,
    ID_BAR_EDGE,
    ID_BAR_SIZE,
    ID_COLOR_BG,
    ID_COLOR_FG,
    ID_COLOR_ACCENT,
    ID_COLOR_BAR_BG,
    ID_COLOR_BAR_FG,
    ID_COLOR_BAR_ACTIVE,
    ID_STATUS,
    ID_OPEN_CONFIG,
    ID_REFRESH,
};

struct ColorBinding {
    int           id = 0;
    const char*   key = "";
    std::uint32_t value = 0;
    std::wstring  label;
};

HWND           g_window   = nullptr;
bool           g_updating = false;
hw::Config     g_config;
std::wstring   g_status;
std::array<ColorBinding, 6> g_colors;

HWND child(int id) {
    return GetDlgItem(g_window, id);
}

void setText(int id, const std::wstring& text) {
    SetWindowTextW(child(id), text.c_str());
}

std::wstring getText(int id) {
    wchar_t buffer[64]{};
    GetWindowTextW(child(id), buffer, static_cast<int>(std::size(buffer)));
    return buffer;
}

int getInt(int id, int fallback) {
    const std::wstring text = getText(id);
    wchar_t*           end   = nullptr;
    const long         value = std::wcstol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != L'\0')
        return fallback;
    return static_cast<int>(value);
}

std::wstring widen(const std::string& text) {
    return std::wstring(text.begin(), text.end());
}

void setStatus(const std::wstring& status) {
    g_status = status;
    setText(ID_STATUS, status);
}

void setOption(const std::string& key, const std::string& value) {
    const std::string response = hw::ipc::send("setoption " + key + " " + value);
    if (response == "ok")
        setStatus(L"applied " + widen(key));
    else if (response.empty())
        setStatus(L"Hyprwin is not running");
    else
        setStatus(L"rejected: " + widen(response));
}

void setFileOptions(const std::vector<std::pair<std::string, std::string>>& values) {
    if (hw::updateConfigKeys(L"hyprwin.conf", values)) {
        g_config = hw::loadConfig(L"hyprwin.conf");
        setStatus(L"saved to hyprwin.conf (the core reloads it automatically)");
    } else
        setStatus(L"could not write hyprwin.conf");
}

bool parseOptionLines(const std::string& response, std::vector<std::pair<std::string, std::string>>& out) {
    if (response.empty())
        return false;

    std::size_t start = 0;
    while (start < response.size()) {
        const auto        end  = response.find('\n', start);
        const std::string line = response.substr(start, end == std::string::npos ? std::string::npos : end - start);
        start                  = end == std::string::npos ? response.size() : end + 1;

        const auto equals = line.find(" = ");
        if (equals != std::string::npos)
            out.emplace_back(line.substr(0, equals), line.substr(equals + 3));
    }
    return true;
}

void refreshColors() {
    for (auto& color : g_colors)
        setText(color.id, color.label + L"  " + widen(hw::formatColor(color.value)));
}

void refreshFromCore() {
    const std::string response = hw::ipc::send("getoption");
    std::vector<std::pair<std::string, std::string>> options;
    const bool online = parseOptionLines(response, options);

    g_updating = true;

    if (!online)
        setStatus(L"Hyprwin is not running");
    else
        for (const auto& [key, value] : options) {
            if (key == "general:tiling")
                CheckDlgButton(g_window, ID_TILING, value == "true" ? BST_CHECKED : BST_UNCHECKED);
            else if (key == "general:gaps_in")
                setText(ID_GAPS_IN, widen(value));
            else if (key == "general:gaps_out")
                setText(ID_GAPS_OUT, widen(value));
            else if (key == "general:workspace")
                setText(ID_WORKSPACE, L"Workspace " + widen(value));
            else if (key == "general:layout") {
                const int index = value == "master" ? 1 : value == "monocle" ? 2 : 0;
                SendMessageW(child(ID_LAYOUT), CB_SETCURSEL, index, 0);
            } else if (key == "master:mfact") {
                const float ratio   = std::strtof(value.c_str(), nullptr);
                const int   percent = static_cast<int>(std::lround(std::clamp(ratio, 0.1f, 0.9f) * 100.f));
                SendMessageW(child(ID_MFACT), TBM_SETPOS, TRUE, percent);
                setText(ID_MFACT_LABEL, L"Master ratio: " + std::to_wstring(percent) + L"%");
            } else if (key == "master:mcount")
                setText(ID_MCOUNT, widen(value));
        }

    // File-owned options.
    CheckDlgButton(g_window, ID_BAR_ENABLED, g_config.barEnabled ? BST_CHECKED : BST_UNCHECKED);
    SendMessageW(child(ID_BAR_EDGE), CB_SETCURSEL, g_config.barEdge == "bottom"   ? 1
                                                   : g_config.barEdge == "left"    ? 2
                                                   : g_config.barEdge == "right"   ? 3
                                                                                   : 0,
                  0);
    setText(ID_BAR_SIZE, std::to_wstring(g_config.barSize));

    g_colors[0].value = g_config.theme.bg;
    g_colors[1].value = g_config.theme.fg;
    g_colors[2].value = g_config.theme.accent;
    g_colors[3].value = g_config.theme.barBg;
    g_colors[4].value = g_config.theme.barFg;
    g_colors[5].value = g_config.theme.barActive;
    refreshColors();

    g_updating = false;
}

void chooseColor(ColorBinding& binding) {
    COLORREF custom[16] = {};

    const std::uint32_t current = binding.value;
    const COLORREF      initial = RGB((current >> 16) & 0xFF, (current >> 8) & 0xFF, current & 0xFF);

    CHOOSECOLORW choose{};
    choose.lStructSize  = sizeof(choose);
    choose.hwndOwner    = g_window;
    choose.rgbResult    = initial;
    choose.lpCustColors = custom;
    choose.Flags        = CC_FULLOPEN | CC_RGBINIT;

    if (!ChooseColorW(&choose))
        return;

    const std::uint32_t value = (static_cast<std::uint32_t>(GetRValue(choose.rgbResult)) << 16) |
                                (static_cast<std::uint32_t>(GetGValue(choose.rgbResult)) << 8) | GetBValue(choose.rgbResult);
    binding.value = value;
    setFileOptions({{binding.key, hw::formatColor(value)}});
    refreshColors();
}

void applyBarGeometry() {
    const bool enabled = IsDlgButtonChecked(g_window, ID_BAR_ENABLED) == BST_CHECKED;
    const int  edge    = static_cast<int>(SendMessageW(child(ID_BAR_EDGE), CB_GETCURSEL, 0, 0));
    const int  size    = std::clamp(getInt(ID_BAR_SIZE, 30), 8, 128);

    static constexpr const char* kEdges[] = {"top", "bottom", "left", "right"};
    setFileOptions({{"bar:enabled", enabled ? "true" : "false"},
                    {"bar:edge", kEdges[std::clamp(edge, 0, 3)]},
                    {"bar:size", std::to_string(size)}});
}

HWND createControl(const wchar_t* className, const wchar_t* text, DWORD style, int x, int y, int width, int height, int id) {
    HWND control = CreateWindowExW(0, className, text, WS_CHILD | WS_VISIBLE | style, x, y, width, height, g_window,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    return control;
}

void createLabel(const wchar_t* text, int x, int y, int width, int id = 0) {
    HWND control = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE, x, y, width, 18, g_window,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
}

void buildControls() {
    // --- General ---
    createLabel(L"General", 16, 12, 200);

    createControl(L"BUTTON", L"Tiling enabled", BS_AUTOCHECKBOX, 16, 36, 220, 20, ID_TILING);

    createLabel(L"Layout", 16, 66, 60);
    HWND layout = createControl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 80, 62, 160, 200, ID_LAYOUT);
    SendMessageW(layout, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"dwindle"));
    SendMessageW(layout, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"master"));
    SendMessageW(layout, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"monocle"));
    SendMessageW(layout, CB_SETCURSEL, 0, 0);

    createLabel(L"Gaps in", 16, 96, 60);
    createControl(L"EDIT", L"8", ES_NUMBER | WS_BORDER, 80, 92, 60, 20, ID_GAPS_IN);
    createLabel(L"Gaps out", 160, 96, 70);
    createControl(L"EDIT", L"16", ES_NUMBER | WS_BORDER, 234, 92, 60, 20, ID_GAPS_OUT);

    createLabel(L"Workspace 1", 16, 124, 200, ID_WORKSPACE);

    // --- Master ---
    createLabel(L"Master", 330, 12, 200);
    createControl(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS, 330, 36, 200, 28, ID_MFACT);
    SendMessageW(child(ID_MFACT), TBM_SETRANGE, TRUE, MAKELPARAM(10, 90));
    createLabel(L"Master ratio: 60%", 330, 68, 220, ID_MFACT_LABEL);
    createLabel(L"Master count", 330, 96, 90);
    createControl(L"EDIT", L"1", ES_NUMBER | WS_BORDER, 430, 92, 50, 20, ID_MCOUNT);

    // --- Bar ---
    createLabel(L"Bar", 16, 160, 200);
    createControl(L"BUTTON", L"Show bar", BS_AUTOCHECKBOX, 16, 184, 220, 20, ID_BAR_ENABLED);
    createLabel(L"Edge", 16, 214, 60);
    HWND edge = createControl(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 80, 210, 160, 200, ID_BAR_EDGE);
    SendMessageW(edge, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"top"));
    SendMessageW(edge, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"bottom"));
    SendMessageW(edge, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"left"));
    SendMessageW(edge, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"right"));
    SendMessageW(edge, CB_SETCURSEL, 0, 0);
    createLabel(L"Size", 16, 244, 60);
    createControl(L"EDIT", L"30", ES_NUMBER | WS_BORDER, 80, 240, 60, 20, ID_BAR_SIZE);

    // --- Theme ---
    createLabel(L"Theme", 330, 160, 220);
    static constexpr int kColorIds[] = {ID_COLOR_BG, ID_COLOR_FG, ID_COLOR_ACCENT, ID_COLOR_BAR_BG, ID_COLOR_BAR_FG, ID_COLOR_BAR_ACTIVE};
    static constexpr const wchar_t* kColorLabels[] = {L"Background", L"Foreground", L"Accent", L"Bar background", L"Bar foreground",
                                                      L"Bar active"};
    for (std::size_t i = 0; i < std::size(kColorIds); ++i) {
        createControl(L"BUTTON", L"", BS_PUSHBUTTON, 330, 184 + static_cast<int>(i) * 26, 220, 22, kColorIds[i]);
        g_colors[i] = ColorBinding{kColorIds[i], "", 0, kColorLabels[i]};
    }
    g_colors[0].key = "theme:bg";
    g_colors[1].key = "theme:fg";
    g_colors[2].key = "theme:accent";
    g_colors[3].key = "theme:bar_bg";
    g_colors[4].key = "theme:bar_fg";
    g_colors[5].key = "theme:bar_active";

    // --- Footer ---
    createControl(L"BUTTON", L"Open config file", BS_PUSHBUTTON, 16, 300, 150, 26, ID_OPEN_CONFIG);
    createControl(L"BUTTON", L"Refresh now", BS_PUSHBUTTON, 176, 300, 120, 26, ID_REFRESH);
    createControl(L"STATIC", L"", 0, 16, 336, 530, 40, ID_STATUS);
}

void openConfigFile() {
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, static_cast<int>(std::size(module)));
    std::wstring path(module);
    if (const auto slash = path.find_last_of(L"\\/"); slash != std::wstring::npos)
        path.resize(slash + 1);
    path += L"hyprwin.conf";

    if (!std::filesystem::exists(path)) {
        hw::updateConfigKeys(path, {});
        setStatus(L"created hyprwin.conf next to this executable");
    }

    ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void onCommand(WPARAM wParam) {
    const int id     = LOWORD(wParam);
    const int notify = HIWORD(wParam);

    if (g_updating)
        return;

    switch (id) {
        case ID_TILING:
            if (notify == BN_CLICKED)
                setOption("general:tiling", IsDlgButtonChecked(g_window, ID_TILING) == BST_CHECKED ? "true" : "false");
            break;
        case ID_LAYOUT:
            if (notify == CBN_SELCHANGE) {
                static constexpr const char* kLayouts[] = {"dwindle", "master", "monocle"};
                const int index = static_cast<int>(SendMessageW(child(ID_LAYOUT), CB_GETCURSEL, 0, 0));
                if (index >= 0 && index < 3)
                    setOption("general:layout", kLayouts[index]);
            }
            break;
        case ID_GAPS_IN:
            if (notify == EN_KILLFOCUS)
                setOption("general:gaps_in", std::to_string(getInt(ID_GAPS_IN, 8)));
            break;
        case ID_GAPS_OUT:
            if (notify == EN_KILLFOCUS)
                setOption("general:gaps_out", std::to_string(getInt(ID_GAPS_OUT, 16)));
            break;
        case ID_MCOUNT:
            if (notify == EN_KILLFOCUS)
                setOption("master:mcount", std::to_string(std::max(1, getInt(ID_MCOUNT, 1))));
            break;
        case ID_BAR_ENABLED:
        case ID_BAR_EDGE:
        case ID_BAR_SIZE:
            if (notify == BN_CLICKED || notify == CBN_SELCHANGE || notify == EN_KILLFOCUS)
                applyBarGeometry();
            break;
        case ID_COLOR_BG: chooseColor(g_colors[0]); break;
        case ID_COLOR_FG: chooseColor(g_colors[1]); break;
        case ID_COLOR_ACCENT: chooseColor(g_colors[2]); break;
        case ID_COLOR_BAR_BG: chooseColor(g_colors[3]); break;
        case ID_COLOR_BAR_FG: chooseColor(g_colors[4]); break;
        case ID_COLOR_BAR_ACTIVE: chooseColor(g_colors[5]); break;
        case ID_OPEN_CONFIG: openConfigFile(); break;
        case ID_REFRESH: refreshFromCore(); break;
        default: break;
    }
}

bool focusIsEdit() {
    const HWND focus = GetFocus();
    if (!focus)
        return false;

    wchar_t className[32]{};
    GetClassNameW(focus, className, static_cast<int>(std::size(className)));
    return wcscmp(className, L"EDIT") == 0;
}

LRESULT CALLBACK windowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_CREATE:
            g_window = hwnd;
            buildControls();
            g_config = hw::loadConfig(L"hyprwin.conf");
            refreshFromCore();
            SetTimer(hwnd, kRefreshTimer, kRefreshMs, nullptr);
            return 0;
        case WM_COMMAND: onCommand(wParam); return 0;
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lParam) == child(ID_MFACT) && !g_updating) {
                const int percent = static_cast<int>(SendMessageW(child(ID_MFACT), TBM_GETPOS, 0, 0));
                setText(ID_MFACT_LABEL, L"Master ratio: " + std::to_wstring(percent) + L"%");
                char buffer[16]{};
                std::snprintf(buffer, sizeof(buffer), "%.2f", percent / 100.0);
                setOption("master:mfact", buffer);
            }
            return 0;
        case WM_TIMER:
            // Do not stomp on text the user is currently typing in.
            if (wParam == kRefreshTimer && !focusIsEdit())
                refreshFromCore();
            return 0;
        case WM_DESTROY: KillTimer(hwnd, kRefreshTimer); PostQuitMessage(0); return 0;
        default: break;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);

    WNDCLASSEXW windowClass{};
    windowClass.cbSize        = sizeof(windowClass);
    windowClass.lpfnWndProc   = windowProc;
    windowClass.hInstance     = instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    if (!RegisterClassExW(&windowClass))
        return 1;

    HWND window = CreateWindowExW(0, kWindowClass, L"Hyprwin Settings", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                  CW_USEDEFAULT, CW_USEDEFAULT, 580, 420, nullptr, nullptr, instance, nullptr);
    if (!window)
        return 1;

    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    return 0;
}
