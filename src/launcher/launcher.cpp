// Hyprwin.exe — single master launcher for the Hyprwin suite.
//
// All suite binaries (core, bar, shell, settings, ctl, api, fonts, config)
// live inside the "bin" subfolder so the user only sees one entry point.
//
//   Hyprwin.exe             start Hyprwin (or show the shell if already running)
//   Hyprwin.exe settings    open the settings panel
//   Hyprwin.exe quit        stop Hyprwin

#include <windows.h>
#include <shellapi.h>

#include <filesystem>
#include <string>

namespace {

namespace fs = std::filesystem;

fs::path binDir() {
    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    return fs::path(module).parent_path() / L"bin";
}

bool start(const fs::path& dir, const wchar_t* exe, const wchar_t* args = L"", int show = SW_SHOWNORMAL) {
    const fs::path  path = dir / exe;
    const HINSTANCE r    = ShellExecuteW(nullptr, L"open", path.c_str(), *args ? args : nullptr, dir.c_str(), show);
    return reinterpret_cast<INT_PTR>(r) > 32;
}

bool coreRunning() {
    if (HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\hyprwin-singleton")) {
        CloseHandle(mutex);
        return true;
    }
    return false;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmdLine, int) {
    const fs::path     dir = binDir();
    std::wstring arg = cmdLine ? cmdLine : L"";
    while (!arg.empty() && (arg.front() == L' ' || arg.front() == L'\t' || arg.front() == L'"'))
        arg.erase(arg.begin());
    while (!arg.empty() && (arg.back() == L' ' || arg.back() == L'\t' || arg.back() == L'"'))
        arg.pop_back();

    if (arg == L"settings")
        return start(dir, L"hyprwin-settings.exe") ? 0 : 1;
    if (arg == L"quit")
        return start(dir, L"hyprwinctl.exe", L"dispatch quit", SW_HIDE) ? 0 : 1;

    if (!fs::exists(dir / L"hyprwin.exe")) {
        MessageBoxW(nullptr, L"Hyprwin is not installed correctly (bin\\hyprwin.exe is missing).", L"Hyprwin", MB_ICONERROR);
        return 1;
    }

    // If the core is already running, bring the shell surface forward instead
    // of triggering the core's "already running" dialog.
    if (coreRunning())
        return start(dir, L"hyprshell.exe") ? 0 : 1;

    return start(dir, L"hyprwin.exe") ? 0 : 1;
}
