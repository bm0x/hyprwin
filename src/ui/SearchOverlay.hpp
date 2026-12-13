// Unified spotlight-style search overlay for Hyprwin:
// searches open windows (focus/restore), Start Menu apps (launch), and user
// files in Desktop/Documents/Downloads (open). Rendered with Direct2D via Gui.
#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

#include "core/Config.hpp"
#include "ui/Gui.hpp"

namespace hw::ui {

class SearchOverlay {
public:
    enum class Kind { Window, App, File };

    struct Entry {
        Kind         kind = Kind::App;
        std::wstring title;
        std::wstring subtitle;
        std::wstring lower;
        std::wstring path;
        HWND         hwnd = nullptr;
    };

    bool create(HINSTANCE instance) {
        if (hwnd_)
            return true;

        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = wndProc;
        wc.hInstance     = instance;
        wc.lpszClassName = L"HyprwinSearchWindow";
        wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
        RegisterClassExW(&wc);

        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Hyprwin Search", WS_POPUP, 0, 0, 640, 460, nullptr,
                                nullptr, instance, this);
        if (!hwnd_)
            return false;

        constexpr DWORD kCornerAttr = 33; // DWMWA_WINDOW_CORNER_PREFERENCE
        const DWORD     round       = 2;  // DWMWCP_ROUND
        DwmSetWindowAttribute(hwnd_, kCornerAttr, &round, sizeof(round));
        gui_.init(hwnd_);
        return true;
    }

    void destroy() {
        if (hwnd_) {
            KillTimer(hwnd_, kCaretTimer);
            DestroyWindow(hwnd_);
            hwnd_ = nullptr;
        }
    }

    void setTheme(const hw::Theme& theme) {
        theme_ = theme;
        gui_.tk = tokensFromTheme(theme_);
        if (hwnd_ && IsWindowVisible(hwnd_))
            InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void setReduceMotion(bool reduce) { gui_.reduceMotion = reduce; }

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
        query_.clear();
        selected_ = 0;
        refreshIndex();
        refilter();

        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR    mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);

        const UINT dpi = GetDpiForWindow(hwnd_);
        const int  w   = MulDiv(640, dpi, 96);
        const int  h   = MulDiv(460, dpi, 96);
        const int  x   = mi.rcWork.left + ((mi.rcWork.right - mi.rcWork.left) - w) / 2;
        const int  y   = mi.rcWork.top + ((mi.rcWork.bottom - mi.rcWork.top) - h) / 4;

        SetWindowPos(hwnd_, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
        gui_.resize();

        const HWND  curFg   = GetForegroundWindow();
        const DWORD curTid  = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
        const DWORD selfTid = GetCurrentThreadId();
        bool        attached = false;
        if (curTid && curTid != selfTid)
            attached = AttachThreadInput(selfTid, curTid, TRUE) != FALSE;
        BringWindowToTop(hwnd_);
        SetForegroundWindow(hwnd_);
        SetFocus(hwnd_);
        if (attached)
            AttachThreadInput(selfTid, curTid, FALSE);

        caretOn_ = true;
        SetTimer(hwnd_, kCaretTimer, 530, nullptr);
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void hide() {
        if (hwnd_) {
            KillTimer(hwnd_, kCaretTimer);
            ShowWindow(hwnd_, SW_HIDE);
        }
    }

    HWND hwnd() const { return hwnd_; }

private:
    static std::wstring toLower(const std::wstring& s) {
        std::wstring out = s;
        for (wchar_t& c : out)
            c = static_cast<wchar_t>(std::towlower(c));
        return out;
    }

    static std::wstring processName(HWND hwnd) {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!pid)
            return {};
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!proc)
            return {};
        wchar_t buf[MAX_PATH]{};
        DWORD   sz = MAX_PATH;
        std::wstring name;
        if (QueryFullProcessImageNameW(proc, 0, buf, &sz))
            name = std::filesystem::path(buf).stem().wstring();
        CloseHandle(proc);
        return name;
    }

    void scanWindows(std::vector<Entry>& out) {
        struct Ctx {
            std::vector<Entry>* out;
            HWND                self;
        } ctx{&out, hwnd_};

        EnumWindows(
            [](HWND h, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (h == c->self || !IsWindowVisible(h))
                    return TRUE;
                if (GetWindowTextLengthW(h) == 0)
                    return TRUE;
                const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
                if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW))
                    return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(h, cls, 64);
                if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0 || wcscmp(cls, L"HyprwinBarWindow") == 0 ||
                    wcscmp(cls, L"HyprwinClockWindow") == 0)
                    return TRUE;

                wchar_t title[256]{};
                GetWindowTextW(h, title, 256);
                std::wstring t(title);
                if (t.empty())
                    return TRUE;
                std::wstring proc = processName(h);
                Entry        e;
                e.kind     = Kind::Window;
                e.title    = t;
                e.subtitle = proc.empty() ? L"Ventana abierta" : proc + L" \u00b7 abierta";
                e.lower    = toLower(t + L" " + proc);
                e.hwnd     = h;
                c->out->push_back(std::move(e));
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
    }

    static std::filesystem::path knownFolder(REFKNOWNFOLDERID id) {
        PWSTR raw = nullptr;
        std::filesystem::path p;
        if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw) {
            p = raw;
            CoTaskMemFree(raw);
        }
        return p;
    }

    static void scanDir(const std::filesystem::path& root, Kind kind, int maxDepth, std::size_t maxCount, std::vector<Entry>& out) {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (root.empty() || !fs::is_directory(root, ec))
            return;

        const auto opts = fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(root, opts, ec), end; it != end && out.size() < maxCount; it.increment(ec)) {
            if (ec) {
                ec.clear();
                continue;
            }
            if (it.depth() > maxDepth) {
                it.disable_recursion_pending();
                continue;
            }
            const auto& p = it->path();
            if (it->is_directory(ec)) {
                const std::wstring name = p.filename().wstring();
                if (!name.empty() && (name[0] == L'.' || name == L"node_modules"))
                    it.disable_recursion_pending();
                continue;
            }
            const std::wstring ext = toLower(p.extension().wstring());
            if (kind == Kind::App) {
                if (ext != L".lnk" && ext != L".exe")
                    continue;
            } else {
                if (ext == L".tmp" || ext == L".ini" || ext == L".lnk")
                    continue;
            }

            Entry e;
            e.kind     = kind;
            e.title    = (kind == Kind::App) ? p.stem().wstring() : p.filename().wstring();
            e.subtitle = (kind == Kind::App) ? L"Aplicaci\u00f3n" : p.parent_path().filename().wstring();
            e.path     = p.wstring();
            e.lower    = toLower(e.title + L" " + e.subtitle);
            out.push_back(std::move(e));
        }
    }

    void refreshIndex() {
        all_.clear();
        scanWindows(all_);

        if (cachedStatic_.empty()) {
            scanDir(knownFolder(FOLDERID_CommonPrograms), Kind::App, 3, 600, cachedStatic_);
            scanDir(knownFolder(FOLDERID_Programs), Kind::App, 3, 1000, cachedStatic_);
            scanDir(knownFolder(FOLDERID_Desktop), Kind::File, 2, 1600, cachedStatic_);
            scanDir(knownFolder(FOLDERID_Documents), Kind::File, 2, 2200, cachedStatic_);
            scanDir(knownFolder(FOLDERID_Downloads), Kind::File, 1, 2600, cachedStatic_);
        }
        all_.insert(all_.end(), cachedStatic_.begin(), cachedStatic_.end());
    }

    void refilter() {
        filtered_.clear();
        const std::wstring q = toLower(query_);
        for (std::size_t i = 0; i < all_.size(); ++i) {
            const auto& e = all_[i];
            if (q.empty()) {
                // With empty query show open windows first, then apps.
                if (e.kind == Kind::Window || filtered_.size() < 12)
                    filtered_.push_back(i);
            } else if (e.lower.find(q) != std::wstring::npos) {
                filtered_.push_back(i);
            }
            if (filtered_.size() >= 60)
                break;
        }
        if (filtered_.empty())
            selected_ = 0;
        else
            selected_ = std::clamp(selected_, 0, static_cast<int>(filtered_.size()) - 1);
    }

    void activateSelected() {
        if (filtered_.empty())
            return;
        const Entry e = all_[filtered_[selected_]];
        hide();
        if (e.kind == Kind::Window && IsWindow(e.hwnd)) {
            if (IsIconic(e.hwnd))
                ShowWindow(e.hwnd, SW_RESTORE);
            else
                ShowWindow(e.hwnd, SW_SHOW);
            SetForegroundWindow(e.hwnd);
        } else if (!e.path.empty()) {
            ShellExecuteW(nullptr, L"open", e.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    void paint() {
        gui_.tk = tokensFromTheme(theme_);
        if (!gui_.begin())
            return;

        const float W = gui_.width(), H = gui_.height();
        gui_.fill({0, 0, W, H}, gui_.tk.bgElevated, radius::lg);
        gui_.stroke({0, 0, W, H}, withAlpha(gui_.tk.accent, 0.45f), radius::lg, 1.5f);

        // Search input box with live blinking vertical caret
        const Rect box{sp::lg, sp::lg, W - 2 * sp::lg, 42};
        gui_.fill(box, gui_.tk.bgBase, radius::md);
        gui_.stroke(box, gui_.tk.accent, radius::md, 1.5f);
        const float textX = box.x + 14.f;
        const float textW = box.w - 28.f;
        gui_.pushClip({textX, box.y, textW, box.h});
        if (query_.empty()) {
            gui_.text({textX + 4.f, box.y, textW - 4.f, box.h}, L"Buscar ventanas abiertas, apps o archivos...",
                      gui_.tk.fgSecondary, type::section, false, 0);
            if (caretOn_)
                gui_.fill({textX, box.y + 11.f, 2.f, 20.f}, gui_.tk.accent, 1.f);
        } else {
            gui_.text({textX, box.y, textW, box.h}, query_, gui_.tk.fgPrimary, type::section, false, 0);
            if (caretOn_) {
                const float cx = textX + gui_.textWidth(query_, type::section, false) + 1.f;
                gui_.fill({std::min(cx, textX + textW - 2.f), box.y + 11.f, 2.f, 20.f}, gui_.tk.accent, 1.f);
            }
        }
        gui_.popClip();

        // Results
        const float listTop = box.y + box.h + sp::md;
        const float rowH    = 40;
        const int   visible = std::max(1, static_cast<int>((H - listTop - 32) / rowH));
        const int   start   = std::max(0, selected_ - visible + 1);

        if (filtered_.empty()) {
            gui_.text({sp::lg, listTop + 20, W - 2 * sp::lg, 28}, L"Sin resultados", gui_.tk.fgSecondary, type::body, false, 1);
        } else {
            for (int r = 0; r < visible && start + r < static_cast<int>(filtered_.size()); ++r) {
                const int   idx = start + r;
                const auto& e   = all_[filtered_[idx]];
                const Rect  rr{sp::lg, listTop + r * rowH, W - 2 * sp::lg, rowH - 4};
                const bool  sel = (idx == selected_);
                const bool  hot = gui_.hit(rr);
                if (sel)
                    gui_.fill(rr, withAlpha(gui_.tk.accent, 0.22f), radius::sm);
                else if (hot)
                    gui_.fill(rr, gui_.tk.hover, radius::sm);
                if (sel)
                    gui_.stroke(rr, withAlpha(gui_.tk.accent, 0.7f), radius::sm, 1.f);

                // Category badge
                const wchar_t* tag = e.kind == Kind::Window ? L"WIN" : e.kind == Kind::App ? L"APP" : L"FILE";
                const Color    tc  = e.kind == Kind::Window ? gui_.tk.ok : e.kind == Kind::App ? gui_.tk.accent : gui_.tk.warn;
                const Rect     br{rr.x + 8, rr.y + 8, 44, rr.h - 16};
                gui_.fill(br, withAlpha(tc, 0.20f), 4);
                gui_.text(br, tag, tc, type::caption, true, 1);

                gui_.text({rr.x + 62, rr.y, rr.w - 210, rr.h}, e.title, gui_.tk.fgPrimary, type::body, sel, 0);
                gui_.text({rr.x + rr.w - 144, rr.y, 136, rr.h}, e.subtitle, gui_.tk.fgSecondary, type::caption, false, 2);
            }
        }

        // Footer hint
        gui_.text({sp::lg, H - 28, W - 2 * sp::lg, 20}, L"Enter abrir/activar  \u00b7  \u2191\u2193 navegar  \u00b7  Esc cerrar",
                  gui_.tk.fgSecondary, type::caption, false, 1);

        gui_.end();
    }

    int hitRow(float y) const {
        const float listTop = sp::lg + 42 + sp::md;
        const float rowH    = 40;
        if (y < listTop)
            return -1;
        const int visible = std::max(1, static_cast<int>((gui_.height() - listTop - 32) / rowH));
        const int start   = std::max(0, selected_ - visible + 1);
        const int r       = static_cast<int>((y - listTop) / rowH);
        if (r < 0 || r >= visible || start + r >= static_cast<int>(filtered_.size()))
            return -1;
        return start + r;
    }

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<SearchOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self     = static_cast<SearchOverlay*>(cs->lpCreateParams);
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
                if (wp == kCaretTimer) {
                    self->caretOn_ = !self->caretOn_;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                break;
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE)
                    self->hide();
                else
                    SetFocus(hwnd);
                return 0;
            case WM_KEYDOWN:
                self->caretOn_ = true;
                if (wp == VK_ESCAPE) {
                    self->hide();
                } else if (wp == VK_RETURN) {
                    self->activateSelected();
                } else if (wp == VK_DOWN && !self->filtered_.empty()) {
                    self->selected_ = (self->selected_ + 1) % static_cast<int>(self->filtered_.size());
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_UP && !self->filtered_.empty()) {
                    self->selected_ = (self->selected_ - 1 + static_cast<int>(self->filtered_.size())) % static_cast<int>(self->filtered_.size());
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wp == VK_BACK && !self->query_.empty()) {
                    self->query_.pop_back();
                    self->refilter();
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
            case WM_MOUSEMOVE: {
                const float s = self->gui_.scale();
                self->gui_.mx = GET_X_LPARAM(lp) / s;
                self->gui_.my = GET_Y_LPARAM(lp) / s;
                if (const int row = self->hitRow(self->gui_.my); row >= 0)
                    self->selected_ = row;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONUP: {
                SetFocus(hwnd);
                self->caretOn_ = true;
                const float s = self->gui_.scale();
                if (const int row = self->hitRow(GET_Y_LPARAM(lp) / s); row >= 0) {
                    self->selected_ = row;
                    self->activateSelected();
                }
                return 0;
            }
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static constexpr UINT_PTR kCaretTimer = 1;
    HWND                    hwnd_       = nullptr;
    bool                    caretOn_    = true;
    hw::Theme               theme_;
    Gui                     gui_;
    std::wstring            query_;
    int                     selected_ = 0;
    std::vector<Entry>      all_;
    std::vector<Entry>      cachedStatic_;
    std::vector<std::size_t> filtered_;
};

} // namespace hw::ui
