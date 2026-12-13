// macOS Launchpad / Dashboard-style visual App Drawer for Hyprwin.
//
// Opened from the Dock's Apps button (completely separate from global Spotlight
// search on Win+Space / Ctrl+Alt+Space). Features:
// - Top search/filter bar with a live blinking vertical caret (|).
// - Mosaic grid (5 columns x 4 visible rows, scrollable) of installed Start Menu
//   applications with their real native Windows icons.
// - Reliable keyboard focus via AttachThreadInput + keyboard/mouse navigation.
// - Smooth open fade/slide animation and HDMI-safe D2D bitmap cache.
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class AppLauncher {
public:
    enum class Category { Apps = 0, System = 1, Dev = 2 };

    struct AppEntry {
        std::wstring name;
        std::wstring lower;
        std::wstring path;
        Category     category   = Category::Apps;
        HICON        hicon      = nullptr;
        bool         iconLoaded = false;
    };

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinAppLauncherWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Apps", WS_POPUP, 0, 0, 760,
                                520, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 0, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        clearCache();
        if (hwnd_) {
            KillTimer(hwnd_, kAnimTimer);
            KillTimer(hwnd_, kCaretTimer);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setConfig(const hw::Config& cfg) {
        theme_  = cfg.theme;
        gui_.tk = tokensFromTheme(theme_);
        if (hwnd_) {
            const COLORREF border = RGB((theme_.accent >> 16) & 0xFF, (theme_.accent >> 8) & 0xFF, theme_.accent & 0xFF);
            DwmSetWindowAttribute(hwnd_, 34, &border, sizeof(border));
            if (IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setReduceMotion(bool r) { gui_.reduceMotion = r; }

    void onDisplayChange() {
        hideImmediate();
        clearBitmaps();
        gui_.resetTarget();
    }

    void toggle() {
        if (!hwnd_)
            return;
        if (IsWindowVisible(hwnd_) && opening_) {
            closeAnimated();
            return;
        }
        show();
    }

    void show() {
        if (!hwnd_)
            return;

        if (apps_.empty())
            scanInstalledApps();

        query_.clear();
        selected_   = 0;
        scrollRow_  = 0;
        caretOn_    = true;
        opening_    = true;
        refilter();

        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);

        const UINT dpi = GetDpiForWindow(hwnd_);
        const int  w   = MulDiv(760, dpi, 96);
        const int  h   = MulDiv(520, dpi, 96);
        const int  x   = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
        const int  y   = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

        baseX_ = x;
        baseY_ = y;
        winW_  = w;
        winH_  = h;

        if (gui_.reduceMotion) {
            anim_ = 1.f;
            SetWindowPos(hwnd_, HWND_TOPMOST, baseX_, baseY_, winW_, winH_, SWP_SHOWWINDOW);
            SetLayeredWindowAttributes(hwnd_, 0, 244, LWA_ALPHA);
        } else {
            anim_ = 0.05f;
            const int startY = baseY_ + MulDiv(18, dpi, 96);
            SetWindowPos(hwnd_, HWND_TOPMOST, baseX_, startY, winW_, winH_, SWP_SHOWWINDOW);
            SetLayeredWindowAttributes(hwnd_, 0, 12, LWA_ALPHA);
            SetTimer(hwnd_, kAnimTimer, 16, nullptr);
        }

        gui_.resize();
        focusReliably(hwnd_);
        SetTimer(hwnd_, kCaretTimer, 530, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void closeAnimated() {
        if (!hwnd_ || !IsWindowVisible(hwnd_))
            return;
        opening_ = false;
        KillTimer(hwnd_, kCaretTimer);
        if (gui_.reduceMotion) {
            hideImmediate();
            return;
        }
        SetTimer(hwnd_, kAnimTimer, 16, nullptr);
    }

    void hideImmediate() {
        if (!hwnd_)
            return;
        opening_ = false;
        anim_    = 0.f;
        KillTimer(hwnd_, kAnimTimer);
        KillTimer(hwnd_, kCaretTimer);
        ShowWindow(hwnd_, SW_HIDE);
    }

    HWND hwnd() const { return hwnd_; }

private:
    static constexpr UINT_PTR kAnimTimer  = 1;
    static constexpr UINT_PTR kCaretTimer = 2;
    static constexpr int      kCols       = 5;
    static constexpr int      kVisRows    = 4;

    static void focusReliably(HWND target) {
        if (!IsWindow(target))
            return;
        const HWND  curFg   = GetForegroundWindow();
        const DWORD curTid  = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
        const DWORD selfTid = GetCurrentThreadId();
        bool        attached = false;
        if (curTid && curTid != selfTid)
            attached = AttachThreadInput(selfTid, curTid, TRUE) != FALSE;

        BringWindowToTop(target);
        SetForegroundWindow(target);
        SetFocus(target);

        if (attached)
            AttachThreadInput(selfTid, curTid, FALSE);
    }

    static std::wstring toLower(const std::wstring& s) {
        std::wstring out = s;
        for (wchar_t& c : out)
            c = static_cast<wchar_t>(std::towlower(c));
        return out;
    }

    static std::wstring knownFolder(REFKNOWNFOLDERID id) {
        PWSTR        raw = nullptr;
        std::wstring out;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
            out = raw;
            CoTaskMemFree(raw);
        }
        return out;
    }

    static bool isNoiseShortcut(const std::wstring& lowerName) {
        static const wchar_t* const kSkip[] = {
            L"uninstall", L"desinstalar", L"readme", L"leeme", L"manual", L"help",
            L"ayuda",     L"license",     L"licencia", L"website", L"changelog",
            L"release notes", L"documentation", L"documentaci",
        };
        for (const wchar_t* s : kSkip) {
            if (lowerName.find(s) != std::wstring::npos)
                return true;
        }
        return false;
    }

    static Category classifyApp(const std::wstring& lowerPath, const std::wstring& lowerName) {
        static const wchar_t* const kSysHints[] = {
            L"windows administrative", L"herramientas administrativas", L"windows system", L"sistema de windows",
            L"windows powershell",     L"windows accessories",          L"accesorios de windows", L"accessibility",
            L"accesibilidad",          L"maintenance",                  L"mantenimiento",  L"system tools",
            L"command prompt",         L"s\u00edmbolo del sistema",     L"powershell",     L"regedit",
            L"registry",               L"event viewer",                 L"visor de eventos", L"services",
            L"servicios",              L"component services",           L"computer management", L"disk cleanup",
            L"defragment",             L"resource monitor",             L"performance monitor", L"task scheduler",
            L"windows defender",       L"firewall",                     L"odbc",           L"iscsi",
            L"print management",       L"recovery drive",               L"system configuration", L"system information",
            L"memory diagnostic",      L"character map",                L"mapa de caracteres", L"narrator",
            L"magnifier",              L"on-screen keyboard",           L"speech recognition", L"steps recorder",
            L"control panel",          L"panel de control",             L"run",            L"ejecutar",
            L"hyper-v",                L"windows tools",                L"herramientas de windows",
        };
        for (const wchar_t* h : kSysHints) {
            if (lowerPath.find(h) != std::wstring::npos || lowerName.find(h) != std::wstring::npos)
                return Category::System;
        }

        static const wchar_t* const kDevHints[] = {
            L"python",   L"node.js", L"git ",     L"git bash", L"git gui",  L"git cmd",
            L"cmake",    L"mingw",   L"msys",     L"cygwin",   L"sdk",      L"x64 native",
            L"x86 native", L"developer command", L"developer powershell", L"visual studio installer",
            L"blend for", L"docker", L"wsl",      L"jdk",      L"java",     L"rust",
            L"go ",      L"ruby",    L"perl",     L"anaconda", L"miniconda", L"qt ",
        };
        for (const wchar_t* h : kDevHints) {
            if (lowerPath.find(h) != std::wstring::npos || lowerName.find(h) != std::wstring::npos)
                return Category::Dev;
        }
        return Category::Apps;
    }

    void scanFolderWin32(const std::wstring& dir, int depth, std::set<std::wstring>& seen) {
        if (dir.empty() || depth > 3)
            return;

        std::wstring pattern = dir;
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
            pattern += L'\\';
        pattern += L'*';

        WIN32_FIND_DATAW fd{};
        HANDLE           find = FindFirstFileW(pattern.c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE)
            return;

        do {
            const std::wstring name(fd.cFileName);
            if (name == L"." || name == L"..")
                continue;
            if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
                continue;

            std::wstring full = dir;
            if (!full.empty() && full.back() != L'\\' && full.back() != L'/')
                full += L'\\';
            full += name;

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                scanFolderWin32(full, depth + 1, seen);
                continue;
            }

            if (name.size() <= 4)
                continue;
            const std::wstring ext = toLower(name.substr(name.size() - 4));
            if (ext != L".lnk" && ext != L".exe")
                continue;

            const std::wstring stem  = name.substr(0, name.size() - 4);
            const std::wstring lower = toLower(stem);
            if (stem.empty() || isNoiseShortcut(lower) || seen.count(lower))
                continue;
            seen.insert(lower);

            AppEntry e;
            e.name     = stem;
            e.lower    = lower;
            e.path     = full;
            e.category = classifyApp(toLower(full), lower);
            apps_.push_back(std::move(e));
        } while (FindNextFileW(find, &fd));

        FindClose(find);
    }

    void scanInstalledApps() {
        clearCache();
        std::set<std::wstring> seen;
        scanFolderWin32(knownFolder(FOLDERID_CommonPrograms), 0, seen);
        scanFolderWin32(knownFolder(FOLDERID_Programs), 0, seen);

        std::sort(apps_.begin(), apps_.end(), [](const AppEntry& a, const AppEntry& b) { return a.lower < b.lower; });
    }

    void clearBitmaps() {
        for (auto& [k, b] : bitmaps_) {
            if (b)
                b->Release();
        }
        bitmaps_.clear();
    }

    void clearCache() {
        clearBitmaps();
        for (auto& a : apps_) {
            if (a.hicon)
                DestroyIcon(a.hicon);
            a.hicon      = nullptr;
            a.iconLoaded = false;
        }
        apps_.clear();
    }

    ID2D1Bitmap* bitmapForApp(AppEntry& app) {
        if (!gui_.rt())
            return nullptr;
        if (gui_.targetGen() != targetGen_) {
            clearBitmaps();
            targetGen_ = gui_.targetGen();
        }
        if (!app.iconLoaded) {
            app.iconLoaded = true;
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(app.path.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON))
                app.hicon = sfi.hIcon;
        }
        if (!app.hicon)
            return nullptr;

        if (auto it = bitmaps_.find(app.hicon); it != bitmaps_.end())
            return it->second;

        constexpr int kSz = 48;
        BITMAPINFO    bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = kSz;
        bmi.bmiHeader.biHeight      = -kSz;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void*   bits   = nullptr;
        HDC     screen = GetDC(nullptr);
        HDC     memDC  = CreateCompatibleDC(screen);
        HBITMAP dib    = CreateDIBSection(screen, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old    = SelectObject(memDC, dib);

        if (bits)
            ZeroMemory(bits, kSz * kSz * 4);
        DrawIconEx(memDC, 0, 0, app.hicon, kSz, kSz, 0, nullptr, DI_NORMAL);

        ID2D1Bitmap* bmp = nullptr;
        if (bits) {
            auto* px = static_cast<std::uint8_t*>(bits);
            for (int i = 0; i < kSz * kSz; ++i) {
                const std::uint8_t a = px[i * 4 + 3];
                px[i * 4 + 0]        = static_cast<std::uint8_t>((px[i * 4 + 0] * a) / 255);
                px[i * 4 + 1]        = static_cast<std::uint8_t>((px[i * 4 + 1] * a) / 255);
                px[i * 4 + 2]        = static_cast<std::uint8_t>((px[i * 4 + 2] * a) / 255);
            }
            const D2D1_BITMAP_PROPERTIES props =
                D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            gui_.rt()->CreateBitmap(D2D1::SizeU(kSz, kSz), bits, kSz * 4, &props, &bmp);
        }

        SelectObject(memDC, old);
        DeleteObject(dib);
        DeleteDC(memDC);
        ReleaseDC(nullptr, screen);

        if (bmp)
            bitmaps_[app.hicon] = bmp;
        return bmp;
    }

    void refilter() {
        filtered_.clear();
        const std::wstring q = toLower(query_);
        for (std::size_t i = 0; i < apps_.size(); ++i) {
            if (q.empty()) {
                if (apps_[i].category == activeCategory_)
                    filtered_.push_back(i);
            } else if (apps_[i].lower.find(q) != std::wstring::npos) {
                filtered_.push_back(i);
            }
        }
        selected_  = filtered_.empty() ? 0 : std::clamp(selected_, 0, static_cast<int>(filtered_.size()) - 1);
        scrollRow_ = 0;
        ensureSelectedVisible();
    }

    int totalRows() const {
        return filtered_.empty() ? 0 : static_cast<int>((filtered_.size() + kCols - 1) / kCols);
    }

    void ensureSelectedVisible() {
        const int row = selected_ / kCols;
        if (row < scrollRow_)
            scrollRow_ = row;
        else if (row >= scrollRow_ + kVisRows)
            scrollRow_ = row - kVisRows + 1;
        const int maxScroll = std::max(0, totalRows() - kVisRows);
        scrollRow_          = std::clamp(scrollRow_, 0, maxScroll);
    }

    void launchPath(const std::wstring& path) {
        if (path.empty())
            return;
        hideImmediate();
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void tickAnimation() {
        if (!hwnd_)
            return;
        const float target = opening_ ? 1.f : 0.f;
        const float speed  = opening_ ? 0.22f : 0.26f;
        anim_ += (target - anim_) * speed;
        if (std::fabs(target - anim_) < 0.02f)
            anim_ = target;

        const float ease  = opening_ ? (1.f - std::pow(1.f - anim_, 3.f)) : (anim_ * anim_);
        const UINT  dpi   = GetDpiForWindow(hwnd_);
        const int   slide = static_cast<int>(std::lround((1.f - ease) * MulDiv(18, dpi, 96)));
        const BYTE  alpha = static_cast<BYTE>(std::clamp(static_cast<int>(ease * 244.f), 0, 244));

        SetWindowPos(hwnd_, HWND_TOPMOST, baseX_, baseY_ + slide, winW_, winH_, SWP_NOACTIVATE);
        SetLayeredWindowAttributes(hwnd_, 0, alpha, LWA_ALPHA);

        if (anim_ == target) {
            KillTimer(hwnd_, kAnimTimer);
            if (!opening_)
                ShowWindow(hwnd_, SW_HIDE);
        }
    }

    void paint() {
        gui_.tk = tokensFromTheme(theme_);
        if (!gui_.begin())
            return;

        const float W = gui_.width(), H = gui_.height();
        gui_.fill({0, 0, W, H}, gui_.tk.bgElevated, radius::lg);
        gui_.stroke({0, 0, W, H}, withAlpha(gui_.tk.accent, 0.50f), radius::lg, 1.5f);

        // Top search bar (always focused while AppLauncher is open)
        const float pad = 20.f;
        const Rect  searchBox{pad, 18.f, W - 2.f * pad, 42.f};
        gui_.fill(searchBox, gui_.tk.bgBase, radius::lg);
        gui_.stroke(searchBox, gui_.tk.accent, radius::lg, 1.5f);
        gui_.icon({searchBox.x + 12.f, searchBox.y, 24.f, searchBox.h}, fluent::kSearch, gui_.tk.accent, 17.f);

        const float textX = searchBox.x + 40.f;
        const float textW = searchBox.w - 76.f;
        gui_.pushClip({textX, searchBox.y, textW, searchBox.h});
        if (query_.empty()) {
            gui_.text({textX + 4.f, searchBox.y, textW - 4.f, searchBox.h}, L"Buscar aplicaciones...", gui_.tk.fgSecondary, type::section,
                      false, 0);
            if (caretOn_)
                gui_.fill({textX, searchBox.y + 11.f, 2.f, 20.f}, gui_.tk.accent, 1.f);
        } else {
            gui_.text({textX, searchBox.y, textW, searchBox.h}, query_, gui_.tk.fgPrimary, type::section, false, 0);
            if (caretOn_) {
                const float cx = textX + gui_.textWidth(query_, type::section, false) + 1.f;
                gui_.fill({std::min(cx, textX + textW - 2.f), searchBox.y + 11.f, 2.f, 20.f}, gui_.tk.accent, 1.f);
            }
        }
        gui_.popClip();

        // Clear button when query is non-empty
        clearRect_ = {searchBox.x + searchBox.w - 34.f, searchBox.y + 7.f, 28.f, 28.f};
        if (!query_.empty()) {
            const bool hotClear = gui_.hit(clearRect_);
            if (hotClear)
                gui_.fill(clearRect_, withAlpha(gui_.tk.fgPrimary, 0.12f), radius::sm);
            gui_.icon(clearRect_, fluent::kDismiss, hotClear ? gui_.tk.fgPrimary : gui_.tk.fgSecondary, 13.f);
        }

        // Category folder pills (keeps user Apps clean; System & Dev tucked into their own folders)
        const wchar_t* const kCatLabels[3] = {L"Aplicaciones", L"Sistema", L"Desarrollo"};
        float                cx            = pad;
        const float          cy            = 68.f;
        for (int c = 0; c < 3; ++c) {
            const float cw  = gui_.textWidth(kCatLabels[c], type::caption, true) + 24.f;
            catRects_[c]    = {cx, cy, cw, 24.f};
            const bool act  = query_.empty() && (static_cast<int>(activeCategory_) == c);
            const bool chot = gui_.hit(catRects_[c]);
            gui_.fill(catRects_[c], act ? withAlpha(gui_.tk.accent, 0.24f) : (chot ? withAlpha(gui_.tk.fgPrimary, 0.08f) : gui_.tk.bgSurface),
                      radius::md);
            gui_.stroke(catRects_[c], act ? gui_.tk.accent : withAlpha(gui_.tk.fgSecondary, 0.25f), radius::md, 1.f);
            gui_.text(catRects_[c], kCatLabels[c], act ? gui_.tk.fgPrimary : gui_.tk.fgSecondary, type::caption, act, 1);
            cx += cw + 8.f;
        }
        const std::wstring countTxt = std::to_wstring(filtered_.size()) + L" elementos";
        gui_.text({cx + 8.f, cy, W - pad - cx - 8.f, 24.f}, countTxt, gui_.tk.fgSecondary, type::caption, false, 2);

        // Visual App Mosaic Grid (5 columns x 4 visible rows)
        gridTop_  = 100.f;
        gridLeft_ = pad;
        gridW_    = W - 2.f * pad - 10.f;
        gridH_    = H - gridTop_ - 34.f;
        cellW_    = gridW_ / static_cast<float>(kCols);
        cellH_    = gridH_ / static_cast<float>(kVisRows);

        tileRects_.clear();
        std::wstring pendingLaunch;

        if (filtered_.empty()) {
            gui_.text({gridLeft_, gridTop_ + 60.f, gridW_, 32.f}, L"No se encontraron aplicaciones", gui_.tk.fgSecondary, type::section,
                      false, 1);
        } else {
            const int startIdx = scrollRow_ * kCols;
            const int endIdx   = std::min(static_cast<int>(filtered_.size()), startIdx + kCols * kVisRows);

            for (int idx = startIdx; idx < endIdx; ++idx) {
                const int   rel  = idx - startIdx;
                const int   row  = rel / kCols;
                const int   col  = rel % kCols;
                const Rect  cell{gridLeft_ + col * cellW_ + 6.f, gridTop_ + row * cellH_ + 4.f, cellW_ - 12.f, cellH_ - 8.f};
                const bool  hot  = gui_.hit(cell);
                const bool  sel  = (idx == selected_);
                auto&       app  = apps_[filtered_[static_cast<std::size_t>(idx)]];

                tileRects_.push_back({cell, idx});

                if (hot || sel) {
                    gui_.fill(cell, hot ? withAlpha(gui_.tk.accent, 0.22f) : withAlpha(gui_.tk.fgPrimary, 0.09f), radius::md);
                    gui_.stroke(cell, withAlpha(gui_.tk.accent, hot ? 0.65f : 0.30f), radius::md, 1.f);
                }

                // Native 44x44 icon centered in upper portion of tile
                const float iconSz = 44.f;
                const float ix     = cell.x + (cell.w - iconSz) * 0.5f;
                const float iy     = cell.y + 10.f;
                if (ID2D1Bitmap* bmp = bitmapForApp(app)) {
                    gui_.rt()->DrawBitmap(bmp, D2D1::RectF(ix, iy, ix + iconSz, iy + iconSz), 1.f,
                                          D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                } else {
                    gui_.fill({ix, iy, iconSz, iconSz}, withAlpha(gui_.tk.accent, 0.18f), radius::md);
                    gui_.icon({ix, iy, iconSz, iconSz}, fluent::kApps, gui_.tk.accent, 22.f);
                }

                // Centered app name clipped cleanly inside tile
                const Rect labelR{cell.x + 6.f, iy + iconSz + 6.f, cell.w - 12.f, cell.h - (iconSz + 18.f)};
                gui_.pushClip(labelR);
                gui_.text(labelR, app.name, (hot || sel) ? gui_.tk.fgPrimary : gui_.tk.fgSecondary, type::caption, sel, 1);
                gui_.popClip();
            }

            // Subtle vertical scrollbar when there are more than kVisRows rows
            const int totR = totalRows();
            if (totR > kVisRows) {
                const float trackX = W - pad + 2.f;
                const float trackH = gridH_ - 8.f;
                const float thumbH = std::max(28.f, trackH * (static_cast<float>(kVisRows) / static_cast<float>(totR)));
                const float frac   = static_cast<float>(scrollRow_) / static_cast<float>(totR - kVisRows);
                const float thumbY = gridTop_ + 4.f + frac * (trackH - thumbH);
                gui_.fill({trackX, gridTop_ + 4.f, 4.f, trackH}, withAlpha(gui_.tk.fgSecondary, 0.14f), 2.f);
                gui_.fill({trackX, thumbY, 4.f, thumbH}, withAlpha(gui_.tk.accent, 0.65f), 2.f);
            }
        }

        // Footer hint
        gui_.text({pad, H - 26.f, W - 2.f * pad, 18.f},
                  L"Escribe para filtrar  \u00b7  Clic abrir  \u00b7  Clic derecho opciones  \u00b7  Esc cerrar", gui_.tk.fgSecondary,
                  type::caption, false, 1);

        gui_.end();

        if (!pendingLaunch.empty())
            launchPath(pendingLaunch);
    }

    void onRightClick(float mx, float my) {
        int hitIdx = -1;
        for (const auto& [r, idx] : tileRects_) {
            if (mx >= r.x && mx <= r.x + r.w && my >= r.y && my <= r.y + r.h) {
                hitIdx = idx;
                break;
            }
        }
        if (hitIdx < 0 || static_cast<std::size_t>(hitIdx) >= filtered_.size())
            return;

        const AppEntry& app  = apps_[filtered_[static_cast<std::size_t>(hitIdx)]];
        HMENU           menu = CreatePopupMenu();
        if (!menu)
            return;

        AppendMenuW(menu, MF_STRING, 1, L"Abrir");
        AppendMenuW(menu, MF_STRING, 2, L"Ejecutar como administrador");
        AppendMenuW(menu, MF_STRING, 3, L"Abrir ubicaci\u00f3n del archivo");

        POINT pt{};
        GetCursorPos(&pt);
        inMenu_ = true;
        SetForegroundWindow(hwnd_);
        const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);
        inMenu_ = false;

        if (cmd == 1) {
            launchPath(app.path);
        } else if (cmd == 2) {
            hideImmediate();
            ShellExecuteW(nullptr, L"runas", app.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (cmd == 3) {
            hideImmediate();
            const std::wstring arg = L"/select,\"" + app.path + L"\"";
            ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
        } else {
            SetFocus(hwnd_);
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<AppLauncher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<AppLauncher*>(cs->lpCreateParams);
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
            case WM_TIMER:
                if (wp == kAnimTimer) {
                    self->tickAnimation();
                    return 0;
                }
                if (wp == kCaretTimer) {
                    self->caretOn_ = !self->caretOn_;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                break;
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE && self->opening_ && !self->inMenu_)
                    self->closeAnimated();
                else if (LOWORD(wp) != WA_INACTIVE)
                    SetFocus(hwnd);
                return 0;
            case WM_KEYDOWN:
                self->caretOn_ = true;
                if (wp == VK_ESCAPE) {
                    if (!self->query_.empty()) {
                        self->query_.clear();
                        self->refilter();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else {
                        self->closeAnimated();
                    }
                } else if (wp == VK_RETURN && !self->filtered_.empty()) {
                    const std::wstring p = self->apps_[self->filtered_[static_cast<std::size_t>(self->selected_)]].path;
                    self->launchPath(p);
                } else if (wp == VK_BACK && !self->query_.empty()) {
                    self->query_.pop_back();
                    self->refilter();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_RIGHT && !self->filtered_.empty()) {
                    self->selected_ = std::min(static_cast<int>(self->filtered_.size()) - 1, self->selected_ + 1);
                    self->ensureSelectedVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_LEFT && !self->filtered_.empty()) {
                    self->selected_ = std::max(0, self->selected_ - 1);
                    self->ensureSelectedVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_DOWN && !self->filtered_.empty()) {
                    self->selected_ = std::min(static_cast<int>(self->filtered_.size()) - 1, self->selected_ + kCols);
                    self->ensureSelectedVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_UP && !self->filtered_.empty()) {
                    self->selected_ = std::max(0, self->selected_ - kCols);
                    self->ensureSelectedVisible();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_CHAR:
                if (wp >= 32 && wp != 127) {
                    self->caretOn_ = true;
                    self->query_.push_back(static_cast<wchar_t>(wp));
                    self->refilter();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_MOUSEWHEEL: {
                const int delta     = GET_WHEEL_DELTA_WPARAM(wp);
                const int maxScroll = std::max(0, self->totalRows() - kVisRows);
                self->scrollRow_    = std::clamp(self->scrollRow_ - (delta > 0 ? 1 : -1), 0, maxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSEMOVE: {
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONUP: {
                SetFocus(hwnd);
                self->caretOn_ = true;
                const float s  = self->gui_.scale();
                const float mx = GET_X_LPARAM(lp) / s;
                const float my = GET_Y_LPARAM(lp) / s;
                self->gui_.mx  = mx;
                self->gui_.my  = my;

                if (!self->query_.empty() && self->gui_.hit(self->clearRect_)) {
                    self->query_.clear();
                    self->refilter();
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                for (int c = 0; c < 3; ++c) {
                    const Rect& cr = self->catRects_[c];
                    if (mx >= cr.x && mx <= cr.x + cr.w && my >= cr.y && my <= cr.y + cr.h) {
                        self->activeCategory_ = static_cast<Category>(c);
                        self->query_.clear();
                        self->refilter();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    }
                }
                for (const auto& [r, idx] : self->tileRects_) {
                    if (mx >= r.x && mx <= r.x + r.w && my >= r.y && my <= r.y + r.h) {
                        const std::wstring p = self->apps_[self->filtered_[static_cast<std::size_t>(idx)]].path;
                        self->launchPath(p);
                        return 0;
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_RBUTTONUP: {
                const float s = self->gui_.scale();
                self->onRightClick(GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s);
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND                              hwnd_      = nullptr;
    hw::Theme                         theme_;
    Gui                               gui_;
    std::wstring                      query_;
    int                               selected_  = 0;
    int                               scrollRow_ = 0;
    bool                              caretOn_        = true;
    bool                              opening_        = false;
    bool                              inMenu_         = false;
    Category                          activeCategory_ = Category::Apps;
    Rect                              catRects_[3]{};
    float                             anim_      = 0.f;
    int                               baseX_     = 0;
    int                               baseY_     = 0;
    int                               winW_      = 760;
    int                               winH_      = 520;
    std::uint32_t                     targetGen_ = 0;
    Rect                              clearRect_{};
    float                             gridTop_   = 92.f;
    float                             gridLeft_  = 20.f;
    float                             gridW_     = 710.f;
    float                             gridH_     = 394.f;
    float                             cellW_     = 142.f;
    float                             cellH_     = 98.f;
    std::vector<AppEntry>             apps_;
    std::vector<std::size_t>          filtered_;
    std::vector<std::pair<Rect, int>> tileRects_;
    std::map<HICON, ID2D1Bitmap*>     bitmaps_;
};

} // namespace hw::ui
