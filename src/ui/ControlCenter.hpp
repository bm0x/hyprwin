// Floating Hyprland Hall-of-Fame inspired Control Center for Hyprwin.
//
// Layout:
//   Row 1: Wi-Fi pill (live SSID) + Bluetooth pill
//   Row 2: Vertical Battery % card + Sliders card (Volume, Mic, Brightness)
//   Row 3: Music Player card (art tile, song/artist, Prev/Play/Next)
//   Row 4: Power / Session bar (Lock, Sign out, Sleep, Restart, Shut down)
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <oleauto.h>
#include <shellapi.h>
#include <wbemidl.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class ControlCenter {
public:
    std::function<void(WORD)> onMediaKey;
    std::function<void()>     onFocusPlayer;

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinControlCenterWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Control Center", WS_POPUP, 0,
                                0, 340, 424, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 240, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        if (hwnd_) {
            KillTimer(hwnd_, kFrameTimer);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setConfig(const hw::Config& cfg) {
        config_ = cfg;
        gui_.tk = tokensFromTheme(config_.theme);
        if (hwnd_) {
            const COLORREF border = RGB((config_.theme.accent >> 16) & 0xFF, (config_.theme.accent >> 8) & 0xFF, config_.theme.accent & 0xFF);
            DwmSetWindowAttribute(hwnd_, 34, &border, sizeof(border));
            if (IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setNowPlaying(const std::wstring& title) {
        if (nowPlaying_ != title) {
            nowPlaying_ = title;
            if (hwnd_ && IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setReduceMotion(bool r) { gui_.reduceMotion = r; }

    void toggle(HMONITOR monitor) {
        if (!hwnd_)
            return;
        if (IsWindowVisible(hwnd_)) {
            hide();
            return;
        }
        show(monitor);
    }

    void show(HMONITOR monitor) {
        if (!hwnd_)
            return;
        refreshHardware();

        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(monitor, &mi))
            return;

        const UINT dpi  = GetDpiForWindow(hwnd_);
        const int  w    = MulDiv(344, dpi, 96);
        const int  h    = MulDiv(426, dpi, 96);
        const int  padX = MulDiv(12, dpi, 96);
        const int  barH = MulDiv(config_.barSize + 12, dpi, 96);

        const int x = mi.rcMonitor.right - w - padX;
        const int y = (config_.barEdge == "bottom") ? (mi.rcMonitor.bottom - h - barH) : (mi.rcMonitor.top + barH);

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
        gui_.resize();
        gui_.setAnim(9001, 0.f);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void hide() {
        if (hwnd_)
            ShowWindow(hwnd_, SW_HIDE);
    }

    bool isVisible() const { return hwnd_ && IsWindowVisible(hwnd_); }

private:
    static constexpr UINT_PTR kFrameTimer = 1;

    // --- Real Windows Core Audio (render + capture) with explicit GUIDs ---
    static IAudioEndpointVolume* getEndpointVolume(EDataFlow flow) {
        static constexpr CLSID kClsidMMDevEnum = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
        static constexpr IID   kIidMMDevEnum   = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
        static constexpr IID   kIidAudioEpVol  = {0x5CDF2C82, 0x841E, 0x4546, {0x97, 0x22, 0x0C, 0xF7, 0x40, 0x78, 0x22, 0x9A}};

        IMMDeviceEnumerator* enumerator = nullptr;
        if (FAILED(CoCreateInstance(kClsidMMDevEnum, nullptr, CLSCTX_ALL, kIidMMDevEnum,
                                    reinterpret_cast<void**>(&enumerator))) ||
            !enumerator)
            return nullptr;

        IMMDevice*            device = nullptr;
        IAudioEndpointVolume* ep     = nullptr;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, eMultimedia, &device)) && device) {
            device->Activate(kIidAudioEpVol, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ep));
            device->Release();
        }
        enumerator->Release();
        return ep;
    }

    static bool readAudio(EDataFlow flow, float& level, bool& muted) {
        if (auto* ep = getEndpointVolume(flow)) {
            BOOL m = FALSE;
            ep->GetMasterVolumeLevelScalar(&level);
            ep->GetMute(&m);
            muted = (m != FALSE);
            ep->Release();
            return true;
        }
        return false;
    }

    static void writeAudioLevel(EDataFlow flow, float level) {
        if (auto* ep = getEndpointVolume(flow)) {
            ep->SetMasterVolumeLevelScalar(std::clamp(level, 0.f, 1.f), nullptr);
            ep->Release();
        }
    }

    static void toggleAudioMute(EDataFlow flow, bool& muted) {
        if (auto* ep = getEndpointVolume(flow)) {
            muted = !muted;
            ep->SetMute(muted ? TRUE : FALSE, nullptr);
            ep->Release();
        }
    }

    // --- Wi-Fi SSID via dynamic wlanapi.dll (no extra link lib needed) ---
    static std::wstring queryWifiSsid() {
        HMODULE mod = LoadLibraryExW(L"wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod)
            return L"Red";

        struct Dot11Ssid { ULONG len; UCHAR ssid[32]; };
        struct WlanAssoc { Dot11Ssid dot11Ssid; int bssType; UCHAR bssid[6]; int phyType; ULONG phyIdx; ULONG quality; ULONG rx; ULONG tx; };
        struct WlanConn { int state; int mode; WCHAR profile[256]; WlanAssoc assoc; };
        struct WlanIface { GUID guid; WCHAR desc[256]; int state; };
        struct WlanIfaceList { DWORD count; DWORD idx; WlanIface info[1]; };

        using FnOpen  = DWORD(WINAPI*)(DWORD, PVOID, PDWORD, PHANDLE);
        using FnClose = DWORD(WINAPI*)(HANDLE, PVOID);
        using FnEnum  = DWORD(WINAPI*)(HANDLE, PVOID, WlanIfaceList**);
        using FnQuery = DWORD(WINAPI*)(HANDLE, const GUID*, int, PVOID, PDWORD, PVOID*, PVOID);
        using FnFree  = VOID(WINAPI*)(PVOID);

        auto fnOpen  = reinterpret_cast<FnOpen>(GetProcAddress(mod, "WlanOpenHandle"));
        auto fnClose = reinterpret_cast<FnClose>(GetProcAddress(mod, "WlanCloseHandle"));
        auto fnEnum  = reinterpret_cast<FnEnum>(GetProcAddress(mod, "WlanEnumInterfaces"));
        auto fnQuery = reinterpret_cast<FnQuery>(GetProcAddress(mod, "WlanQueryInterface"));
        auto fnFree  = reinterpret_cast<FnFree>(GetProcAddress(mod, "WlanFreeMemory"));

        std::wstring result = L"Wi-Fi";
        HANDLE       client = nullptr;
        DWORD        ver    = 0;
        if (fnOpen && fnClose && fnEnum && fnQuery && fnFree && fnOpen(2, nullptr, &ver, &client) == ERROR_SUCCESS) {
            WlanIfaceList* list = nullptr;
            if (fnEnum(client, nullptr, &list) == ERROR_SUCCESS && list) {
                for (DWORD i = 0; i < list->count; ++i) {
                    if (list->info[i].state == 1 /*wlan_interface_state_connected*/) {
                        DWORD     sz   = 0;
                        WlanConn* conn = nullptr;
                        if (fnQuery(client, &list->info[i].guid, 7 /*current_connection*/, nullptr, &sz, reinterpret_cast<PVOID*>(&conn),
                                    nullptr) == ERROR_SUCCESS &&
                            conn) {
                            const ULONG len = std::min<ULONG>(conn->assoc.dot11Ssid.len, 32);
                            if (len > 0) {
                                result.clear();
                                for (ULONG k = 0; k < len; ++k)
                                    result.push_back(static_cast<wchar_t>(conn->assoc.dot11Ssid.ssid[k]));
                            }
                            fnFree(conn);
                            break;
                        }
                    }
                }
                fnFree(list);
            }
            fnClose(client, nullptr);
        }
        FreeLibrary(mod);
        return result;
    }

    // --- Native WMI Brightness (laptop internal panels) + dxva2.dll fallback (external DDC/CI) ---
    static IWbemServices* connectWmi() {
        IWbemLocator* loc = nullptr;
        if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator, reinterpret_cast<void**>(&loc))) || !loc)
            return nullptr;
        IWbemServices* svc = nullptr;
        BSTR           ns  = SysAllocString(L"ROOT\\WMI");
        if (SUCCEEDED(loc->ConnectServer(ns, nullptr, nullptr, nullptr, 0, nullptr, nullptr, &svc)) && svc) {
            CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE,
                              nullptr, EOAC_NONE);
        }
        SysFreeString(ns);
        loc->Release();
        return svc;
    }

    bool readWmiBrightness(float& outFrac) {
        IWbemServices* svc = connectWmi();
        if (!svc)
            return false;
        bool                 ok  = false;
        IEnumWbemClassObject* en = nullptr;
        BSTR                 wql = SysAllocString(L"WQL");
        BSTR                 q   = SysAllocString(L"SELECT CurrentBrightness FROM WmiMonitorBrightness");
        if (SUCCEEDED(svc->ExecQuery(wql, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) && en) {
            IWbemClassObject* obj = nullptr;
            ULONG             ret = 0;
            if (SUCCEEDED(en->Next(WBEM_INFINITE, 1, &obj, &ret)) && ret > 0 && obj) {
                VARIANT v;
                VariantInit(&v);
                if (SUCCEEDED(obj->Get(L"CurrentBrightness", 0, &v, nullptr, nullptr))) {
                    const int pct = (v.vt == VT_UI1) ? v.bVal : (v.vt == VT_I4 ? v.lVal : -1);
                    if (pct >= 0 && pct <= 100) {
                        outFrac = pct / 100.f;
                        ok      = true;
                    }
                }
                VariantClear(&v);
                obj->Release();
            }
            en->Release();
        }
        SysFreeString(q);
        SysFreeString(wql);
        svc->Release();
        return ok;
    }

    bool writeWmiBrightness(int pct) {
        IWbemServices* svc = connectWmi();
        if (!svc)
            return false;
        bool                  ok        = false;
        BSTR                  clsName   = SysAllocString(L"WmiMonitorBrightnessMethods");
        BSTR                  methName  = SysAllocString(L"WmiSetBrightness");
        BSTR                  wql       = SysAllocString(L"WQL");
        BSTR                  q         = SysAllocString(L"SELECT * FROM WmiMonitorBrightnessMethods");
        IWbemClassObject*     cls       = nullptr;
        IWbemClassObject*     inSig     = nullptr;
        IEnumWbemClassObject* en        = nullptr;

        if (SUCCEEDED(svc->GetObject(clsName, 0, nullptr, &cls, nullptr)) && cls &&
            SUCCEEDED(cls->GetMethod(methName, 0, &inSig, nullptr)) && inSig &&
            SUCCEEDED(svc->ExecQuery(wql, q, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &en)) && en) {
            IWbemClassObject* inst = nullptr;
            ULONG             ret  = 0;
            while (SUCCEEDED(en->Next(WBEM_INFINITE, 1, &inst, &ret)) && ret > 0 && inst) {
                VARIANT pathVar;
                VariantInit(&pathVar);
                if (SUCCEEDED(inst->Get(L"__PATH", 0, &pathVar, nullptr, nullptr)) && pathVar.vt == VT_BSTR) {
                    IWbemClassObject* inParams = nullptr;
                    if (SUCCEEDED(inSig->SpawnInstance(0, &inParams)) && inParams) {
                        VARIANT vTimeout, vLevel;
                        VariantInit(&vTimeout);
                        VariantInit(&vLevel);
                        vTimeout.vt   = VT_I4;
                        vTimeout.lVal = 0;
                        vLevel.vt     = VT_UI1;
                        vLevel.bVal   = static_cast<BYTE>(std::clamp(pct, 5, 100));
                        inParams->Put(L"Timeout", 0, &vTimeout, 0);
                        inParams->Put(L"Brightness", 0, &vLevel, 0);
                        if (SUCCEEDED(svc->ExecMethod(pathVar.bstrVal, methName, 0, nullptr, inParams, nullptr, nullptr)))
                            ok = true;
                        inParams->Release();
                    }
                }
                VariantClear(&pathVar);
                inst->Release();
            }
        }
        if (en) en->Release();
        if (inSig) inSig->Release();
        if (cls) cls->Release();
        SysFreeString(q);
        SysFreeString(wql);
        SysFreeString(methName);
        SysFreeString(clsName);
        svc->Release();
        return ok;
    }

    struct PhysMon { HANDLE h; WCHAR desc[128]; };
    void applyBrightness(float frac) {
        brightness_ = std::clamp(frac, 0.05f, 1.f);
        const int pct = static_cast<int>(std::lround(brightness_ * 100.f));
        if (writeWmiBrightness(pct))
            return;

        HMODULE mod = LoadLibraryExW(L"dxva2.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!mod)
            return;
        using FnCount = BOOL(WINAPI*)(HMONITOR, LPDWORD);
        using FnGet   = BOOL(WINAPI*)(HMONITOR, DWORD, PhysMon*);
        using FnSetB  = BOOL(WINAPI*)(HANDLE, DWORD);
        using FnDest  = BOOL(WINAPI*)(DWORD, PhysMon*);
        auto fnCount  = reinterpret_cast<FnCount>(GetProcAddress(mod, "GetNumberOfPhysicalMonitorsFromHMONITOR"));
        auto fnGet    = reinterpret_cast<FnGet>(GetProcAddress(mod, "GetPhysicalMonitorsFromHMONITOR"));
        auto fnSetB   = reinterpret_cast<FnSetB>(GetProcAddress(mod, "SetMonitorBrightness"));
        auto fnDest   = reinterpret_cast<FnDest>(GetProcAddress(mod, "DestroyPhysicalMonitors"));
        if (fnCount && fnGet && fnSetB && fnDest) {
            const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
            DWORD          cnt = 0;
            if (fnCount(mon, &cnt) && cnt > 0 && cnt <= 4) {
                PhysMon mons[4]{};
                if (fnGet(mon, cnt, mons)) {
                    fnSetB(mons[0].h, static_cast<DWORD>(pct));
                    fnDest(cnt, mons);
                }
            }
        }
        FreeLibrary(mod);
    }

    void refreshHardware() {
        wifiSsid_ = queryWifiSsid();
        if (wifiSsid_.size() > 14)
            wifiSsid_ = wifiSsid_.substr(0, 13) + L"\u2026";

        SYSTEM_POWER_STATUS sps{};
        if (GetSystemPowerStatus(&sps) && sps.BatteryLifePercent <= 100) {
            hasBattery_ = (sps.BatteryFlag & 128) == 0;
            batteryPct_ = sps.BatteryLifePercent;
            charging_   = (sps.ACLineStatus == 1);
        } else {
            hasBattery_ = false;
            batteryPct_ = 100;
            charging_   = true;
        }

        readAudio(eRender, vol_, volMuted_);
        readAudio(eCapture, mic_, micMuted_);
        readWmiBrightness(brightness_);
    }

    static std::wstring systemBinary(const wchar_t* name) {
        wchar_t sysDir[MAX_PATH]{};
        const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
        if (n > 0 && n < MAX_PATH)
            return std::wstring(sysDir, n) + L"\\" + name;
        return name;
    }

    void runPowerAction(int idx) {
        hide();
        if (idx == 0) {
            LockWorkStation();
        } else if (idx == 1) {
            if (MessageBoxW(nullptr, L"\u00bfCerrar la sesi\u00f3n actual de Windows?", L"Hyprwin",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) == IDYES)
                ExitWindowsEx(EWX_LOGOFF, 0);
        } else if (idx == 2) {
            if (HMODULE p = LoadLibraryExW(L"powrprof.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
                using FnSuspend = BOOLEAN(WINAPI*)(BOOLEAN, BOOLEAN, BOOLEAN);
                if (auto fn = reinterpret_cast<FnSuspend>(GetProcAddress(p, "SetSuspendState")))
                    fn(FALSE, FALSE, FALSE);
                FreeLibrary(p);
            }
        } else if (idx == 3) {
            if (MessageBoxW(nullptr, L"\u00bfReiniciar el equipo ahora?", L"Hyprwin",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) == IDYES) {
                const std::wstring exe = systemBinary(L"shutdown.exe");
                ShellExecuteW(nullptr, L"open", exe.c_str(), L"/r /t 0", nullptr, SW_HIDE);
            }
        } else if (idx == 4) {
            if (MessageBoxW(nullptr, L"\u00bfApagar el equipo ahora?", L"Hyprwin",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_TOPMOST) == IDYES) {
                const std::wstring exe = systemBinary(L"shutdown.exe");
                ShellExecuteW(nullptr, L"open", exe.c_str(), L"/s /t 0", nullptr, SW_HIDE);
            }
        }
    }

    void paint() {
        auto& g = gui_;
        g.tk    = tokensFromTheme(config_.theme);
        if (!g.begin())
            return;

        const float W = g.width(), H = g.height();
        const float showT = g.anim(9001, 1.f);
        g.translate(0.f, (1.f - showT) * -10.f);

        g.fill({0, 0, W, H}, g.tk.bgBase, radius::lg);
        g.stroke({0, 0, W, H}, withAlpha(g.tk.accent, 0.45f), radius::lg, 1.2f);

        const float pad = 12.f;
        const float gap = 10.f;
        float       y   = pad;

        bool        doWifi        = false;
        bool        doBt          = false;
        bool        doFocusPlayer = false;
        WORD        pendingMedia  = 0;
        int         pendingPower  = -1;

        // --- Row 1: Wi-Fi + Bluetooth pills ---
        {
            const float halfW = (W - 2 * pad - gap) * 0.5f;
            const Rect  wifiR{pad, y, halfW, 42.f};
            const Rect  btR{pad + halfW + gap, y, halfW, 42.f};

            const float wh = g.anim(10, g.hit(wifiR) ? 1.f : 0.f);
            g.fill(wifiR, mix(g.tk.bgSurface, g.tk.bgElevated, wh), radius::md);
            g.stroke(wifiR, withAlpha(g.tk.accent, 0.25f + 0.35f * wh), radius::md);
            g.icon({wifiR.x + 10.f, wifiR.y, 24.f, wifiR.h}, fluent::kWifi, g.tk.accent, 17.f);
            g.text({wifiR.x + 38.f, wifiR.y, wifiR.w - 46.f, wifiR.h}, wifiSsid_, g.tk.fgPrimary, type::caption + 0.5f, true, 0);
            if (!g.down && g.hit(wifiR) && clickPending_)
                doWifi = true;

            const float bh = g.anim(11, g.hit(btR) ? 1.f : 0.f);
            g.fill(btR, mix(g.tk.bgSurface, g.tk.bgElevated, bh), radius::md);
            g.stroke(btR, withAlpha(g.tk.accent, 0.25f + 0.35f * bh), radius::md);
            g.icon({btR.x + 10.f, btR.y, 24.f, btR.h}, fluent::kBluetooth, g.tk.accent, 17.f);
            g.text({btR.x + 38.f, btR.y, btR.w - 46.f, btR.h}, L"Bluetooth", g.tk.fgPrimary, type::caption + 0.5f, true, 0);
            if (!g.down && g.hit(btR) && clickPending_)
                doBt = true;

            y += 42.f + gap;
        }

        // --- Row 2: Battery vertical card (left) + Sliders card (right) ---
        {
            const float rowH = 114.f;
            const float batW = 64.f;
            const Rect  batR{pad, y, batW, rowH};
            const Rect  slR{pad + batW + gap, y, W - 2 * pad - batW - gap, rowH};

            // Battery card
            g.fill(batR, g.tk.bgSurface, radius::md);
            g.stroke(batR, g.tk.borderSubtle, radius::md);
            const float pct  = std::clamp(batteryPct_ / 100.f, 0.05f, 1.f);
            const float fillH = (batR.h - 4.f) * pct;
            g.fill({batR.x + 2.f, batR.y + batR.h - 2.f - fillH, batR.w - 4.f, fillH}, withAlpha(g.tk.accent, 0.22f), radius::md - 2.f);
            g.icon({batR.x, batR.y + 20.f, batR.w, 28.f}, charging_ ? fluent::kBatteryCharge : fluent::kBattery, g.tk.accent, 22.f);
            const std::wstring bLabel = hasBattery_ ? (std::to_wstring(batteryPct_) + L"%") : L"AC";
            g.text({batR.x, batR.y + 56.f, batR.w, 24.f}, bLabel, g.tk.fgPrimary, type::body, true, 1);

            // Sliders card (Volume, Mic, Brightness)
            g.fill(slR, g.tk.bgSurface, radius::md);
            g.stroke(slR, g.tk.borderSubtle, radius::md);

            const float sx = slR.x + 40.f;
            const float sw = slR.w - 86.f;
            const float px = sx + sw + 6.f;

            // Volume
            const Rect volIconR{slR.x + 10.f, slR.y + 10.f, 26.f, 26.f};
            g.icon(volIconR, volMuted_ ? fluent::kSpeakerMute : fluent::kSpeaker, volMuted_ ? g.tk.error : g.tk.accent, 17.f);
            if (!g.down && g.hit(volIconR) && clickPending_)
                toggleAudioMute(eRender, volMuted_);
            if (g.slider(30, {sx, slR.y + 13.f, sw, 20.f}, vol_, 0.f, 1.f)) {
                if (volMuted_ && vol_ > 0.f)
                    toggleAudioMute(eRender, volMuted_);
                writeAudioLevel(eRender, vol_);
            }
            g.text({px, slR.y + 10.f, 34.f, 26.f}, std::to_wstring(static_cast<int>(std::lround(vol_ * 100.f))) + L"%",
                   g.tk.fgSecondary, type::caption - 0.5f, false, 2);

            // Mic
            const Rect micIconR{slR.x + 10.f, slR.y + 44.f, 26.f, 26.f};
            g.icon(micIconR, micMuted_ ? fluent::kMicOff : fluent::kMic, micMuted_ ? g.tk.error : g.tk.accent, 17.f);
            if (!g.down && g.hit(micIconR) && clickPending_)
                toggleAudioMute(eCapture, micMuted_);
            if (g.slider(31, {sx, slR.y + 47.f, sw, 20.f}, mic_, 0.f, 1.f)) {
                if (micMuted_ && mic_ > 0.f)
                    toggleAudioMute(eCapture, micMuted_);
                writeAudioLevel(eCapture, mic_);
            }
            g.text({px, slR.y + 44.f, 34.f, 26.f}, std::to_wstring(static_cast<int>(std::lround(mic_ * 100.f))) + L"%",
                   g.tk.fgSecondary, type::caption - 0.5f, false, 2);

            // Brightness
            const Rect briIconR{slR.x + 10.f, slR.y + 78.f, 26.f, 26.f};
            g.icon(briIconR, fluent::kBrightness, g.tk.accent, 17.f);
            if (g.slider(32, {sx, slR.y + 81.f, sw, 20.f}, brightness_, 0.05f, 1.f))
                applyBrightness(brightness_);
            g.text({px, slR.y + 78.f, 34.f, 26.f}, std::to_wstring(static_cast<int>(std::lround(brightness_ * 100.f))) + L"%",
                   g.tk.fgSecondary, type::caption - 0.5f, false, 2);

            y += rowH + gap;
        }

        // --- Row 3: Music Player card (Hall-of-Fame style) ---
        {
            const float cardH = 148.f;
            const Rect  mc{pad, y, W - 2 * pad, cardH};
            g.fill(mc, g.tk.bgSurface, radius::md);
            g.stroke(mc, g.tk.borderSubtle, radius::md);

            // Album art tile on the left
            const Rect art{mc.x + 12.f, mc.y + 12.f, 92.f, 92.f};
            g.fill(art, withAlpha(g.tk.accent, 0.18f), radius::sm);
            g.stroke(art, withAlpha(g.tk.accent, 0.45f), radius::sm);
            g.icon(art, fluent::kMusicNote, g.tk.accent, 34.f);
            if (!g.down && g.hit(art) && clickPending_)
                doFocusPlayer = true;

            // Split "Artist - Song" if present
            std::wstring track  = nowPlaying_.empty() ? L"Sin reproducci\u00f3n" : nowPlaying_;
            std::wstring artist = nowPlaying_.empty() ? L"Spotify / YouTube / VLC" : L"Reproduciendo ahora";
            if (const auto sep = nowPlaying_.find(L" - "); sep != std::wstring::npos) {
                artist = nowPlaying_.substr(0, sep);
                track  = nowPlaying_.substr(sep + 3);
            }
            if (track.size() > 22)  track  = track.substr(0, 21) + L"\u2026";
            if (artist.size() > 24) artist = artist.substr(0, 23) + L"\u2026";

            g.text({art.x + art.w + 14.f, mc.y + 28.f, mc.w - art.w - 38.f, 24.f}, track, g.tk.fgPrimary, type::section, true, 0);
            g.text({art.x + art.w + 14.f, mc.y + 56.f, mc.w - art.w - 38.f, 20.f}, artist, g.tk.fgSecondary, type::caption, false, 0);

            // Centered Prev / Play-Pause / Next buttons at bottom of music card
            const float btnSz = 30.f;
            const float bx    = mc.x + (mc.w - (3 * btnSz + 2 * 16.f)) * 0.5f;
            const float by    = mc.y + cardH - 36.f;
            static constexpr wchar_t kIcons[3] = {fluent::kPrevious, fluent::kPlay, fluent::kNext};
            static constexpr WORD    kVks[3]   = {VK_MEDIA_PREV_TRACK, VK_MEDIA_PLAY_PAUSE, VK_MEDIA_NEXT_TRACK};
            for (int i = 0; i < 3; ++i) {
                const Rect  br{bx + i * (btnSz + 16.f), by, btnSz, btnSz};
                const float h = g.anim(50 + i, g.hit(br) ? 1.f : 0.f);
                if (i == 1)
                    g.fill(br, mix(g.tk.accent, g.tk.fgPrimary, 0.12f * h), btnSz * 0.5f);
                else if (h > 0.01f)
                    g.fill(br, withAlpha(g.tk.accent, 0.18f * h), btnSz * 0.5f);
                g.icon(br, kIcons[i], i == 1 ? g.tk.accentFg : mix(g.tk.fgPrimary, g.tk.accent, h), 16.f);
                if (!g.down && g.hit(br) && clickPending_)
                    pendingMedia = kVks[i];
            }

            y += cardH + gap;
        }

        // --- Row 4: Power / Session bar (5 buttons) ---
        {
            const float btnH = 44.f;
            const float btnW = (W - 2 * pad - 4 * 8.f) / 5.f;
            static constexpr wchar_t        kPowIcons[5]  = {fluent::kLock, fluent::kSignOut, fluent::kSleep, fluent::kRestart, fluent::kPower};
            static constexpr const wchar_t* kPowLabels[5] = {L"Bloquear", L"Cerrar sesi\u00f3n", L"Suspender", L"Reiniciar", L"Apagar"};

            std::wstring powerHint;
            for (int i = 0; i < 5; ++i) {
                const Rect  pr{pad + i * (btnW + 8.f), y, btnW, btnH};
                const bool  hot = g.hit(pr);
                const float h   = g.anim(70 + i, hot ? 1.f : 0.f);
                if (hot)
                    powerHint = kPowLabels[i];
                const Color hi = (i == 4) ? g.tk.error : g.tk.accent;
                g.fill(pr, mix(g.tk.bgSurface, withAlpha(hi, 0.28f), h), radius::md);
                g.stroke(pr, mix(g.tk.borderSubtle, hi, h), radius::md);
                g.icon(pr, kPowIcons[i], mix(g.tk.fgPrimary, hi, h), 19.f);
                if (!g.down && hot && clickPending_)
                    pendingPower = i;
            }

            if (!powerHint.empty())
                g.text({pad, y + btnH + 4.f, W - 2 * pad, 18.f}, powerHint, g.tk.fgSecondary, type::caption, false, 1);
        }

        g.resetTransform();
        clickPending_ = false;
        const bool again = g.end();
        if (again && !frameTimer_) {
            SetTimer(hwnd_, kFrameTimer, 16, nullptr);
            frameTimer_ = true;
        } else if (!again && frameTimer_) {
            KillTimer(hwnd_, kFrameTimer);
            frameTimer_ = false;
        }

        // Execute window-activating actions strictly AFTER g.end() to avoid D2D re-entrancy.
        if (doWifi)
            ShellExecuteW(nullptr, L"open", L"ms-settings:network-wifi", nullptr, nullptr, SW_SHOWNORMAL);
        else if (doBt)
            ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL);
        else if (doFocusPlayer && onFocusPlayer) {
            hide();
            onFocusPlayer();
        } else if (pendingMedia && onMediaKey) {
            onMediaKey(pendingMedia);
        } else if (pendingPower >= 0) {
            runPowerAction(pendingPower);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<ControlCenter*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<ControlCenter*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
        if (!self)
            return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
            case WM_ERASEBKGND: return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                BeginPaint(hwnd, &ps);
                self->paint();
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_SIZE: self->gui_.resize(); return 0;
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE)
                    self->hide();
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE)
                    self->hide();
                return 0;
            case WM_MOUSEMOVE: {
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONDOWN: {
                SetCapture(hwnd);
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                self->gui_.down = self->gui_.downEdge = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd); // process downEdge synchronously so sliders latch even on quick clicks
                return 0;
            }
            case WM_LBUTTONUP: {
                ReleaseCapture();
                const float s       = self->gui_.scale();
                self->gui_.mx       = GET_X_LPARAM(lp) / s;
                self->gui_.my       = GET_Y_LPARAM(lp) / s;
                self->gui_.down     = false;
                self->clickPending_ = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                UpdateWindow(hwnd);
                return 0;
            }
            case WM_TIMER:
                if (wp == kFrameTimer)
                    InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND         hwnd_ = nullptr;
    hw::Config   config_;
    Gui          gui_;
    bool         frameTimer_   = false;
    bool         clickPending_ = false;
    std::wstring wifiSsid_     = L"Wi-Fi";
    std::wstring nowPlaying_;
    bool         hasBattery_   = false;
    int          batteryPct_   = 100;
    bool         charging_     = true;
    float        vol_          = 0.7f;
    bool         volMuted_     = false;
    float        mic_          = 0.8f;
    bool         micMuted_     = false;
    float        brightness_   = 0.8f;
};

} // namespace hw::ui
