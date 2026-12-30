#pragma once
// Small shared layer for the three GUI programs: per-monitor DPI, fonts, dark mode.
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <vssym32.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ui {

struct Theme {
    bool dark = false;
    COLORREF bg = 0, field = 0, text = 0, dim = 0, line = 0, accent = 0, accentHot = 0, bad = 0, good = 0;
    HBRUSH bgBrush = nullptr, fieldBrush = nullptr, lineBrush = nullptr;
};
inline Theme t;
inline UINT dpi = 96;
inline HFONT font = nullptr, fontBold = nullptr, fontTitle = nullptr;

inline int S(int v) { return MulDiv(v, int(dpi), 96); }

// uxtheme and dwmapi come from System32 at run time: a setup program may sit in a Downloads folder next to
// planted DLLs, and only a few system DLLs are safe to import by name there.
template <typename Fn>
inline Fn sys(const wchar_t* dll, const char* name) {
    HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    FARPROC p = m ? GetProcAddress(m, name) : nullptr;
    Fn f = nullptr;
    std::memcpy(&f, &p, sizeof(f));
    return f;
}
inline void set_theme(HWND h, const wchar_t* name, const wchar_t* list = nullptr) {
    static auto fn = sys<HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR)>(L"uxtheme.dll", "SetWindowTheme");
    if (fn) fn(h, name, list);
}

inline constexpr wchar_t kThemeKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

inline void load_theme() {
    DWORD light = 1, n = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, kThemeKey, L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &n);
    HIGHCONTRASTW hc{sizeof(hc), 0, nullptr};
    const bool contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
#ifdef UWU_TEST_HOOKS
    if (const wchar_t* e = _wgetenv(L"UWU_TEST_LIGHT")) light = *e == L'1';
#endif
    t.dark = !light && !contrast;
    if (t.dark) {
        t.bg = RGB(32, 32, 32); t.field = RGB(43, 43, 43); t.text = RGB(240, 240, 240); t.dim = RGB(165, 165, 165);
        t.line = RGB(62, 62, 62); t.accent = RGB(58, 118, 75); t.accentHot = RGB(66, 130, 84);
        t.bad = RGB(255, 130, 130); t.good = RGB(120, 210, 140);
    } else if (contrast) {
        t.bg = GetSysColor(COLOR_WINDOW); t.field = t.bg; t.text = GetSysColor(COLOR_WINDOWTEXT); t.dim = t.text;
        t.line = t.text; t.accent = GetSysColor(COLOR_HIGHLIGHT); t.accentHot = t.accent; t.bad = t.text; t.good = t.text;
    } else {
        t.bg = RGB(249, 249, 249); t.field = RGB(255, 255, 255); t.text = RGB(26, 26, 26); t.dim = RGB(96, 96, 96);
        t.line = RGB(220, 220, 220); t.accent = RGB(47, 90, 59); t.accentHot = RGB(60, 110, 74);
        t.bad = RGB(190, 30, 30); t.good = RGB(20, 120, 50);
    }
    for (HBRUSH* b : {&t.bgBrush, &t.fieldBrush, &t.lineBrush}) if (*b) DeleteObject(*b);
    t.bgBrush = CreateSolidBrush(t.bg);
    t.fieldBrush = CreateSolidBrush(t.field);
    t.lineBrush = CreateSolidBrush(t.line);
    // Undocumented but stable since Windows 10 1903; it only makes menus and scroll bars dark.
    using ModeFn = int(WINAPI*)(int);
    static ModeFn mode = [] {
        HMODULE m = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        FARPROC p = m ? GetProcAddress(m, MAKEINTRESOURCEA(135)) : nullptr;
        ModeFn f = nullptr;
        std::memcpy(&f, &p, sizeof(f));
        return f;
    }();
    if (mode) mode(t.dark ? 2 : 3);  // force dark : force light
}

inline void theme_window(HWND h) {
    static auto fn = sys<HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD)>(L"dwmapi.dll", "DwmSetWindowAttribute");
    BOOL on = t.dark;
    if (fn) fn(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &on, sizeof(on));
}

inline LRESULT CALLBACK header_text_proc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (m == WM_NOTIFY && t.dark && reinterpret_cast<NMHDR*>(l)->code == NM_CUSTOMDRAW) {
        auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(l);
        if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->dwDrawStage == CDDS_ITEMPREPAINT) { SetTextColor(cd->hdc, t.text); return CDRF_DODEFAULT; }
    }
    if (m == WM_NCDESTROY) RemoveWindowSubclass(h, header_text_proc, id);
    return DefSubclassProc(h, m, w, l);
}

inline void theme_control(HWND h) {
    wchar_t c[64]{};
    GetClassNameW(h, c, 64);
    const wchar_t* dark = L"DarkMode_Explorer";
    if (!_wcsicmp(c, L"ComboBox") || !_wcsicmp(c, L"Edit")) dark = L"DarkMode_CFD";
    if (!_wcsicmp(c, L"Edit") && (GetWindowLongPtrW(h, GWL_STYLE) & ES_MULTILINE)) dark = L"DarkMode_Explorer";  // for its scroll bar
    if (!_wcsicmp(c, PROGRESS_CLASSW)) {
        set_theme(h, L"", L"");
        SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) & ~WS_EX_STATICEDGE);
        SetWindowLongPtrW(h, GWL_STYLE, GetWindowLongPtrW(h, GWL_STYLE) & ~WS_BORDER);
        SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        SendMessageW(h, PBM_SETBARCOLOR, 0, LPARAM(t.accent));
        SendMessageW(h, PBM_SETBKCOLOR, 0, LPARAM(t.line));
        return;
    }
    set_theme(h, t.dark ? dark : L"Explorer");
    if (!_wcsicmp(c, WC_LISTVIEWW)) {
        SendMessageW(h, LVM_SETBKCOLOR, 0, LPARAM(t.field));
        SendMessageW(h, LVM_SETTEXTBKCOLOR, 0, LPARAM(t.field));
        SendMessageW(h, LVM_SETTEXTCOLOR, 0, LPARAM(t.text));
        set_theme(reinterpret_cast<HWND>(SendMessageW(h, LVM_GETHEADER, 0, 0)), t.dark ? L"DarkMode_ItemsView" : L"Explorer");
        SetWindowSubclass(h, header_text_proc, 1, 0);
    }
}

inline void make_fonts() {
    for (HFONT* f : {&font, &fontBold, &fontTitle}) if (*f) DeleteObject(*f);
    auto mk = [](int px, int weight) {
        return CreateFontW(-S(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    };
    font = mk(12, FW_NORMAL);
    fontBold = mk(12, FW_SEMIBOLD);
    fontTitle = mk(20, FW_SEMIBOLD);
}

// Reads the DPI of the window's monitor and rebuilds the fonts.
inline void set_dpi(HWND h, UINT forced = 0) {
    dpi = forced ? forced : h ? GetDpiForWindow(h) : GetDpiForSystem();
#ifdef UWU_TEST_HOOKS
    if (const wchar_t* e = _wgetenv(L"UWU_TEST_DPI")) dpi = UINT(_wtoi(e));
#endif
    if (!dpi) dpi = 96;
    make_fonts();
}

inline HWND add(HWND parent, const wchar_t* cls, const wchar_t* text, DWORD style, int id, DWORD ex = 0) {
    HWND h = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, parent,
                             reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(h, WM_SETFONT, WPARAM(font), TRUE);
    theme_control(h);
    return h;
}

inline std::wstring text_of(HWND h) {
    std::wstring s(size_t(GetWindowTextLengthW(h)), L'\0');
    if (!s.empty()) GetWindowTextW(h, s.data(), int(s.size()) + 1);
    return s;
}

inline bool checked(HWND h) { return SendMessageW(h, BM_GETCHECK, 0, 0) == BST_CHECKED; }
inline void check(HWND h, bool on) { SendMessageW(h, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0); }

// WM_CTLCOLOR*: returns 0 when the default is fine.
inline LRESULT ctl_color(UINT msg, WPARAM wp) {
    HDC dc = reinterpret_cast<HDC>(wp);
    SetTextColor(dc, t.text);
    if (msg == WM_CTLCOLOREDIT || msg == WM_CTLCOLORLISTBOX) {
        SetBkColor(dc, t.field);
        return LRESULT(t.fieldBrush);
    }
    SetBkColor(dc, t.bg);
    return LRESULT(t.bgBrush);
}

// NM_CUSTOMDRAW of buttons: the accent colour for `primary`, and readable check boxes in dark mode
// (Windows draws their text black there).
inline LRESULT draw_button(NMCUSTOMDRAW* cd, HWND primary) {
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND h = cd->hdr.hwndFrom;
    const LONG_PTR kind = GetWindowLongPtrW(h, GWL_STYLE) & BS_TYPEMASK;
    const bool box = kind == BS_AUTOCHECKBOX, radio = kind == BS_AUTORADIOBUTTON;
    const bool off = !IsWindowEnabled(h), hot = cd->uItemState & CDIS_HOT, down = cd->uItemState & CDIS_SELECTED;
    const bool focus = GetFocus() == h && !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS);
    RECT rc = cd->rc;
    const std::wstring s = text_of(h);
    HGDIOBJ oldFont = nullptr;
    if (h == primary && !off) {
        FillRect(cd->hdc, &rc, t.bgBrush);
        HBRUSH b = CreateSolidBrush(hot && !down ? t.accentHot : t.accent);
        HPEN pen = CreatePen(PS_SOLID, S(1), focus ? t.text : t.accent);
        HGDIOBJ ob = SelectObject(cd->hdc, b), op = SelectObject(cd->hdc, pen);
        RoundRect(cd->hdc, rc.left, rc.top, rc.right, rc.bottom, S(8), S(8));
        SelectObject(cd->hdc, ob);
        SelectObject(cd->hdc, op);
        DeleteObject(b);
        DeleteObject(pen);
        SetTextColor(cd->hdc, RGB(255, 255, 255));
        SetBkMode(cd->hdc, TRANSPARENT);
        oldFont = SelectObject(cd->hdc, fontBold);
        DrawTextW(cd->hdc, s.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | (SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEACCEL ? DT_HIDEPREFIX : 0));
        SelectObject(cd->hdc, oldFont);
        return CDRF_SKIPDEFAULT;
    }
    if (!t.dark || !(box || radio)) return CDRF_DODEFAULT;
    FillRect(cd->hdc, &rc, t.bgBrush);
    static auto open = sys<HTHEME(WINAPI*)(HWND, LPCWSTR)>(L"uxtheme.dll", "OpenThemeData");
    static auto close = sys<HRESULT(WINAPI*)(HTHEME)>(L"uxtheme.dll", "CloseThemeData");
    static auto draw = sys<HRESULT(WINAPI*)(HTHEME, HDC, int, int, LPCRECT, LPCRECT)>(L"uxtheme.dll", "DrawThemeBackground");
    const int g = S(13), top = rc.top + (rc.bottom - rc.top - g) / 2;
    RECT gr{rc.left, top, rc.left + g, top + g};
    if (HTHEME th = open ? open(h, L"Button") : nullptr) {
        const int st = (off ? 4 : down ? 3 : hot ? 2 : 1) + (checked(h) ? 4 : 0);
        draw(th, cd->hdc, box ? BP_CHECKBOX : BP_RADIOBUTTON, st, &gr, nullptr);
        close(th);
    }
    rc.left += g + S(5);
    SetTextColor(cd->hdc, off ? RGB(110, 110, 110) : t.text);
    SetBkMode(cd->hdc, TRANSPARENT);
    oldFont = SelectObject(cd->hdc, reinterpret_cast<HFONT>(SendMessageW(h, WM_GETFONT, 0, 0)));
    const UINT hide = SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEACCEL ? DT_HIDEPREFIX : 0;
    DrawTextW(cd->hdc, s.c_str(), -1, &rc, DT_VCENTER | DT_SINGLELINE | hide);
    if (focus) {
        RECT fr = rc;
        DrawTextW(cd->hdc, s.c_str(), -1, &fr, DT_CALCRECT | DT_SINGLELINE);
        const int mid = (rc.top + rc.bottom) / 2, half = (fr.bottom - fr.top) / 2;
        fr.top = mid - half; fr.bottom = mid + half; fr.left -= 2; fr.right += 2;
        DrawFocusRect(cd->hdc, &fr);
    }
    SelectObject(cd->hdc, oldFont);
    return CDRF_SKIPDEFAULT;
}

inline HICON app_icon(int size) {
    return static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR));
}

inline HWND main_window(const wchar_t* cls, const wchar_t* title, WNDPROC proc, DWORD style, int w, int h) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = app_icon(GetSystemMetrics(SM_CXICON));
    wc.hIconSm = app_icon(GetSystemMetrics(SM_CXSMICON));
    wc.lpszClassName = cls;
    RegisterClassExW(&wc);
    // WM_CREATE already knows the monitor, so the size is set after creation.
    HWND wnd = CreateWindowExW(0, cls, title, style, CW_USEDEFAULT, CW_USEDEFAULT, 400, 300, nullptr, nullptr, wc.hInstance, nullptr);
    if (!wnd) return nullptr;
    RECT r{0, 0, S(w), S(h)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, GetDpiForWindow(wnd));
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(wnd, MONITOR_DEFAULTTONEAREST), &mi);
    const int maxW = mi.rcWork.right - mi.rcWork.left, maxH = mi.rcWork.bottom - mi.rcWork.top;
    int cw = r.right - r.left, ch = r.bottom - r.top;
#ifdef UWU_TEST_HOOKS
    if (_wgetenv(L"UWU_TEST_OFFSCREEN")) {
        SetWindowPos(wnd, HWND_BOTTOM, 20000, 20000, cw, ch, SWP_NOACTIVATE);
        return wnd;
    }
#endif
    cw = std::min(cw, maxW);
    ch = std::min(ch, maxH);
    SetWindowPos(wnd, nullptr, mi.rcWork.left + (maxW - cw) / 2, mi.rcWork.top + (maxH - ch) / 2, cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
    return wnd;
}

inline void refresh_theme(HWND h) {
    load_theme();
    theme_window(h);
    EnumChildWindows(h, [](HWND c, LPARAM) -> BOOL { theme_control(c); return TRUE; }, 0);
    RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

} // namespace ui
