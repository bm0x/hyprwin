#include "ShellWindows.hpp"

#include <windows.h>

#include <iterator>
#include <vector>

namespace hw::platform {

constexpr UINT    kSpawnWorkerW    = 0x052C; // undocumented: asks Progman for the icon WorkerW
constexpr wchar_t kProgmanClass[]  = L"Progman";
constexpr wchar_t kTrayClass[]     = L"Shell_TrayWnd";
constexpr wchar_t kSecondTrayClass[] = L"Shell_SecondaryTrayWnd";
constexpr wchar_t kDefViewClass[]  = L"SHELLDLL_DefView";
constexpr wchar_t kListViewClass[] = L"SysListView32";

// The handles a surface was hidden with. Cached so the watchdog only has to
// call IsWindowVisible() a couple of times a second instead of walking every
// window on the desktop again.
struct Surface {
    bool              active = false;
    std::vector<HWND> handles;
};

Surface g_taskbar;
Surface g_icons;
bool    g_savedWorkAreaValid = false;
RECT    g_savedWorkArea{};

void expandWorkAreaForHiddenTaskbar() {
    if (!g_savedWorkAreaValid) {
        if (SystemParametersInfoW(SPI_GETWORKAREA, 0, &g_savedWorkArea, 0))
            g_savedWorkAreaValid = true;
    }
    const HMONITOR primary = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO    mi{sizeof(mi)};
    if (GetMonitorInfoW(primary, &mi)) {
        RECT full = mi.rcMonitor;
        SystemParametersInfoW(SPI_SETWORKAREA, 0, &full, SPIF_SENDCHANGE);
    }
}

void restoreSavedWorkArea() {
    if (!g_savedWorkAreaValid)
        return;
    RECT restore = g_savedWorkArea;
    SystemParametersInfoW(SPI_SETWORKAREA, 0, &restore, SPIF_SENDCHANGE);
    g_savedWorkAreaValid = false;
}

struct ClassQuery {
    const wchar_t*     className;
    std::vector<HWND>* out;
};

BOOL CALLBACK matchTopLevel(HWND hwnd, LPARAM data) {
    auto* query = reinterpret_cast<ClassQuery*>(data);

    wchar_t name[64]{};
    GetClassNameW(hwnd, name, static_cast<int>(std::size(name)));
    if (lstrcmpiW(name, query->className) == 0)
        query->out->push_back(hwnd);

    return TRUE;
}

std::vector<HWND> topLevelWindows(const wchar_t* className) {
    std::vector<HWND> out;
    ClassQuery        query{className, &out};
    EnumWindows(matchTopLevel, reinterpret_cast<LPARAM>(&query));
    return out;
}

void pushIconLayer(std::vector<HWND>& out, HWND view) {
    out.push_back(view);
    if (const HWND list = FindWindowExW(view, nullptr, kListViewClass, nullptr))
        out.push_back(list);
}

BOOL CALLBACK matchDefView(HWND parent, LPARAM data) {
    auto* out = reinterpret_cast<std::vector<HWND>*>(data);

    if (const HWND view = FindWindowExW(parent, nullptr, kDefViewClass, nullptr))
        pushIconLayer(*out, view);

    return TRUE;
}

// The icon layer lives in a SHELLDLL_DefView that Explorer keeps under
// Progman or under a WorkerW it only creates on demand, so ask for the
// WorkerW first and then collect every copy that exists.
std::vector<HWND> desktopIconViews() {
    if (const HWND progman = FindWindowW(kProgmanClass, nullptr))
        SendMessageTimeoutW(progman, kSpawnWorkerW, 0, 0, SMTO_ABORTIFHUNG, 1000, nullptr);

    std::vector<HWND> views;
    EnumWindows(matchDefView, reinterpret_cast<LPARAM>(&views));
    return views;
}

bool anyDead(const std::vector<HWND>& handles) {
    for (const HWND handle : handles) {
        if (!IsWindow(handle))
            return true;
    }
    return false;
}

// Guarded with IsWindowVisible() so a watchdog tick on an already-hidden
// surface does not send a single message.
void showOrHide(const std::vector<HWND>& handles, bool show) {
    for (const HWND handle : handles) {
        if (!IsWindow(handle))
            continue;

        if (show) {
            if (!IsWindowVisible(handle))
                ShowWindow(handle, SW_SHOWNA);
        } else if (IsWindowVisible(handle))
            ShowWindow(handle, SW_HIDE);
    }
}

void applyTaskbar(bool hide) {
    if (!hide) {
        if (g_taskbar.active) {
            showOrHide(g_taskbar.handles, true);
            restoreSavedWorkArea();
        }
        g_taskbar.active = false;
        g_taskbar.handles.clear();
        return;
    }

    if (g_taskbar.handles.empty() || anyDead(g_taskbar.handles)) {
        g_taskbar.handles = topLevelWindows(kTrayClass);

        const std::vector<HWND> secondary = topLevelWindows(kSecondTrayClass);
        g_taskbar.handles.insert(g_taskbar.handles.end(), secondary.begin(), secondary.end());
    }

    const bool wasActive = g_taskbar.active;
    showOrHide(g_taskbar.handles, false);
    g_taskbar.active = true;
    if (!wasActive)
        expandWorkAreaForHiddenTaskbar();
}

void applyIcons(bool hide) {
    if (!hide) {
        if (g_icons.active)
            showOrHide(g_icons.handles, true);
        g_icons.active = false;
        g_icons.handles.clear();
        return;
    }

    if (g_icons.handles.empty() || anyDead(g_icons.handles))
        g_icons.handles = desktopIconViews();

    showOrHide(g_icons.handles, false);
    g_icons.active = true;
}

void setShellSurfaceHidden(bool hideTaskbar, bool hideDesktop) {
    applyTaskbar(hideTaskbar);
    applyIcons(hideDesktop);
}

void restoreShellSurface() {
    setShellSurfaceHidden(false, false);
}

}
