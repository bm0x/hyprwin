// Floating rounded Desktop Icons & Mini File Explorer card (Ctrl+Alt+D).
//
// Gives instant access to hidden Desktop icons, Downloads, and Documents with
// real Windows Shell icons, folder navigation (click folder to enter, Back to
// go up), and 1-click file/shortcut launch.
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "core/Config.hpp"
#include "ui/FluentIcons.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class DesktopDrawer {
public:
    struct Item {
        std::wstring          name;
        std::filesystem::path path;
        bool                  isDir = false;
        HICON                 hicon = nullptr;
    };

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinDesktopDrawerWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Files", WS_POPUP, 0, 0, 560,
                                440, nullptr, nullptr, instance, this);
        if (!hwnd_)
            return false;

        SetLayeredWindowAttributes(hwnd_, 0, 240, LWA_ALPHA);
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, 33, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        clearIcons();
        if (hwnd_) {
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setTheme(const hw::Theme& theme) {
        theme_  = theme;
        gui_.tk = tokensFromTheme(theme_);
        if (hwnd_) {
            const COLORREF border = RGB((theme_.accent >> 16) & 0xFF, (theme_.accent >> 8) & 0xFF, theme_.accent & 0xFF);
            DwmSetWindowAttribute(hwnd_, 34, &border, sizeof(border));
            if (IsWindowVisible(hwnd_))
                InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void setReduceMotion(bool r) { gui_.reduceMotion = r; }

    void toggle() {
        if (!hwnd_)
            return;
        if (IsWindowVisible(hwnd_)) {
            hide();
            return;
        }
        show();
    }

    void show() {
        if (!hwnd_)
            return;
        if (currentDir_.empty())
            selectTab(0);
        else
            loadDirectory(currentDir_);

        POINT pt{};
        GetCursorPos(&pt);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);

        const UINT dpi = GetDpiForWindow(hwnd_);
        const int  w   = MulDiv(580, dpi, 96);
        const int  h   = MulDiv(450, dpi, 96);
        const int  x   = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
        const int  y   = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 2;

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
        gui_.resize();
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void hide() {
        if (hwnd_)
            ShowWindow(hwnd_, SW_HIDE);
    }

private:
    static std::filesystem::path knownFolder(REFKNOWNFOLDERID id) {
        PWSTR                 raw = nullptr;
        std::filesystem::path p;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
            p = raw;
            CoTaskMemFree(raw);
        }
        return p;
    }

    void selectTab(int tab) {
        activeTab_ = std::clamp(tab, 0, 2);
        scroll_    = 0;
        const std::filesystem::path dir = activeTab_ == 0 ? knownFolder(FOLDERID_Desktop)
                                        : activeTab_ == 1 ? knownFolder(FOLDERID_Downloads)
                                                          : knownFolder(FOLDERID_Documents);
        loadDirectory(dir);
    }

    void clearIcons() {
        for (auto& [k, b] : bitmaps_) {
            if (b)
                b->Release();
        }
        bitmaps_.clear();
        for (auto& item : items_) {
            if (item.hicon)
                DestroyIcon(item.hicon);
        }
        items_.clear();
    }

    void scanFolderWin32(const std::filesystem::path& dir, std::vector<Item>& dirs, std::vector<Item>& files) {
        if (dir.empty())
            return;
        std::wstring pattern = dir.wstring();
        if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/')
            pattern += L'\\';
        pattern += L'*';

        WIN32_FIND_DATAW fd{};
        HANDLE           find = FindFirstFileW(pattern.c_str(), &fd);
        if (find == INVALID_HANDLE_VALUE)
            return;

        do {
            const std::wstring name(fd.cFileName);
            if (name == L"." || name == L".." || lstrcmpiW(name.c_str(), L"desktop.ini") == 0)
                continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)
                continue;

            const std::filesystem::path p = dir / name;
            Item                        it;
            it.path  = p;
            it.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            it.name  = (!it.isDir && p.extension() == L".lnk") ? p.stem().wstring() : name;

            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(p.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON))
                it.hicon = sfi.hIcon;

            if (it.isDir)
                dirs.push_back(std::move(it));
            else
                files.push_back(std::move(it));
        } while (FindNextFileW(find, &fd));

        FindClose(find);
    }

    void loadDirectory(std::filesystem::path dir) {
        clearIcons();
        currentDir_ = std::move(dir);
        scroll_     = 0;

        if (currentDir_.empty())
            return;

        std::vector<Item> dirs, files;
        scanFolderWin32(currentDir_, dirs, files);
        // On the Desktop root, also include Public Desktop shortcuts (just like Windows Desktop).
        if (activeTab_ == 0 && currentDir_ == knownFolder(FOLDERID_Desktop))
            scanFolderWin32(knownFolder(FOLDERID_PublicDesktop), dirs, files);

        auto byName = [](const Item& a, const Item& b) { return lstrcmpiW(a.name.c_str(), b.name.c_str()) < 0; };
        std::sort(dirs.begin(), dirs.end(), byName);
        std::sort(files.begin(), files.end(), byName);
        items_.reserve(dirs.size() + files.size());
        for (auto& d : dirs)  items_.push_back(std::move(d));
        for (auto& f : files) items_.push_back(std::move(f));
    }

    ID2D1Bitmap* bitmapFor(HICON hicon) {
        if (!hicon || !gui_.rt())
            return nullptr;
        if (bitmapGen_ != gui_.targetGen()) {
            for (auto& [k, b] : bitmaps_) {
                if (b)
                    b->Release();
            }
            bitmaps_.clear();
            bitmapGen_ = gui_.targetGen();
        }
        if (auto it = bitmaps_.find(hicon); it != bitmaps_.end())
            return it->second;

        constexpr int kSz = 24;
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
            std::memset(bits, 0, kSz * kSz * 4);
        DrawIconEx(memDC, 0, 0, hicon, kSz, kSz, 0, nullptr, DI_NORMAL);

        ID2D1Bitmap* bmp = nullptr;
        if (bits) {
            D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            gui_.rt()->CreateBitmap(D2D1::SizeU(kSz, kSz), bits, kSz * 4, props, &bmp);
        }

        SelectObject(memDC, old);
        DeleteObject(dib);
        DeleteDC(memDC);
        ReleaseDC(nullptr, screen);

        if (bmp)
            bitmaps_[hicon] = bmp;
        return bmp;
    }

    void paint() {
        auto& g = gui_;
        g.tk    = tokensFromTheme(theme_);
        if (!g.begin())
            return;

        const float W = g.width(), H = g.height();
        g.fill({0, 0, W, H}, g.tk.bgElevated, radius::lg);
        g.stroke({0, 0, W, H}, withAlpha(g.tk.accent, 0.45f), radius::lg, 1.2f);

        // Header tabs: Escritorio | Descargas | Documentos + Back button
        static constexpr const wchar_t* kTabs[3] = {L"Escritorio", L"Descargas", L"Documentos"};
        float tx = 14.f;
        for (int i = 0; i < 3; ++i) {
            tabRects_[i] = {tx, 12.f, 108.f, 28.f};
            const bool active = (activeTab_ == i);
            g.fill(tabRects_[i], active ? g.tk.accent : (g.hit(tabRects_[i]) ? g.tk.hover : g.tk.bgSurface), radius::sm);
            g.text(tabRects_[i], kTabs[i], active ? g.tk.accentFg : g.tk.fgPrimary, type::caption + 0.5f, active, 1);
            tx += 116.f;
        }

        // Back / Up folder button on the right
        upRect_ = {W - 96.f, 12.f, 82.f, 28.f};
        g.fill(upRect_, g.hit(upRect_) ? g.tk.hover : g.tk.bgSurface, radius::sm);
        g.stroke(upRect_, g.tk.borderSubtle, radius::sm);
        g.text(upRect_, L"\u2190 Subir", g.tk.fgPrimary, type::caption, false, 1);

        // Current path subtitle
        std::wstring pathStr = currentDir_.wstring();
        if (pathStr.size() > 64)
            pathStr = L"\u2026" + pathStr.substr(pathStr.size() - 63);
        g.text({16.f, 46.f, W - 32.f, 18.f}, pathStr, g.tk.fgSecondary, type::caption - 0.5f, false, 0);

        // 2-column grid of items
        const float listTop = 68.f;
        const float listBot = H - 28.f;
        const float rowH    = 36.f;
        const int   cols    = 2;
        const float colW    = (W - 28.f - 8.f) / cols;
        const int   visRows = std::max(1, static_cast<int>((listBot - listTop) / rowH));
        const int   maxScr  = std::max(0, (static_cast<int>(items_.size()) + cols - 1) / cols - visRows);
        scroll_             = std::clamp(scroll_, 0, maxScr);

        itemRects_.clear();
        itemIdx_.clear();

        if (items_.empty()) {
            g.text({16.f, listTop + 24.f, W - 32.f, 24.f}, L"Carpeta vac\u00eda", g.tk.fgSecondary, type::body, false, 1);
        } else {
            for (int r = 0; r < visRows; ++r) {
                for (int c = 0; c < cols; ++c) {
                    const int idx = (scroll_ + r) * cols + c;
                    if (idx >= static_cast<int>(items_.size()))
                        break;
                    const auto& item = items_[idx];
                    const Rect  ir{14.f + c * (colW + 8.f), listTop + r * rowH, colW, rowH - 4.f};
                    itemRects_.push_back(ir);
                    itemIdx_.push_back(idx);

                    const bool hot = g.hit(ir);
                    g.fill(ir, hot ? withAlpha(g.tk.accent, 0.20f) : g.tk.bgSurface, radius::sm);
                    if (hot)
                        g.stroke(ir, withAlpha(g.tk.accent, 0.65f), radius::sm);

                    if (ID2D1Bitmap* bmp = bitmapFor(item.hicon)) {
                        const D2D1_RECT_F dest{ir.x + 8.f, ir.y + 6.f, ir.x + 28.f, ir.y + 26.f};
                        g.rt()->DrawBitmap(bmp, dest, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    } else {
                        g.icon({ir.x + 6.f, ir.y + 4.f, 24.f, 24.f}, item.isDir ? fluent::kApps : fluent::kDocument, g.tk.accent, 15.f);
                    }

                    std::wstring label = item.name;
                    if (label.size() > 26)
                        label = label.substr(0, 25) + L"\u2026";
                    g.text({ir.x + 36.f, ir.y, ir.w - 44.f, ir.h}, label, item.isDir ? g.tk.accent : g.tk.fgPrimary, type::caption + 0.5f,
                           item.isDir, 0);
                }
            }
        }

        // Footer
        g.text({16.f, H - 24.f, W - 32.f, 18.f}, L"Clic: abrir carpeta / archivo  \u00b7  Rueda: desplazarse  \u00b7  Esc: cerrar",
               g.tk.fgSecondary, type::caption - 0.5f, false, 1);

        g.end();
    }

    void onClick(float fx, float fy) {
        for (int i = 0; i < 3; ++i) {
            if (tabRects_[i].contains(fx, fy)) {
                selectTab(i);
                InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
        if (upRect_.contains(fx, fy) && currentDir_.has_parent_path() && currentDir_.parent_path() != currentDir_) {
            loadDirectory(currentDir_.parent_path());
            InvalidateRect(hwnd_, nullptr, FALSE);
            return;
        }
        for (std::size_t i = 0; i < itemRects_.size(); ++i) {
            if (itemRects_[i].contains(fx, fy)) {
                const auto& item = items_[itemIdx_[i]];
                if (item.isDir) {
                    const std::filesystem::path nextDir = item.path;
                    loadDirectory(nextDir);
                    InvalidateRect(hwnd_, nullptr, FALSE);
                } else {
                    const std::wstring target = item.path.wstring();
                    hide();
                    ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return;
            }
        }
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<DesktopDrawer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<DesktopDrawer*>(cs->lpCreateParams);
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
                else if (wp == VK_BACK && self->currentDir_.has_parent_path()) {
                    self->loadDirectory(self->currentDir_.parent_path());
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_MOUSEWHEEL: {
                const int d = GET_WHEEL_DELTA_WPARAM(wp);
                self->scroll_ += (d > 0 ? -2 : 2);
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
                const float s = self->gui_.scale();
                self->onClick(GET_X_LPARAM(lp) / s, GET_Y_LPARAM(lp) / s);
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    HWND                          hwnd_ = nullptr;
    hw::Theme                     theme_;
    Gui                           gui_;
    int                           activeTab_ = 0;
    int                           scroll_    = 0;
    std::filesystem::path         currentDir_;
    std::vector<Item>             items_;
    std::vector<Rect>             itemRects_;
    std::vector<int>              itemIdx_;
    Rect                          tabRects_[3]{};
    Rect                          upRect_{};
    std::map<HICON, ID2D1Bitmap*> bitmaps_;
    std::uint32_t                 bitmapGen_ = 0;
};

} // namespace hw::ui
