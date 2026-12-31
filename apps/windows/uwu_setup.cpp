// UwU-Setup.exe and uninstall.exe: the same program, built with a payload or with UWU_UNINSTALLER.
// The window runs without admin rights. For "all users" it starts itself again elevated and without a window;
// that copy reports its progress back, so "open now" at the end never runs a program as administrator.
#include "uwu_install.hpp"
#include "uwu_ui.hpp"

#include <shellapi.h>

#include <cstdio>
#include <thread>

using namespace uwu;

namespace {

#ifdef UWU_UNINSTALLER
constexpr bool kRemover = true;
constexpr wchar_t kTitle[] = L"Remove UwU-Compression";
#else
constexpr bool kRemover = false;
constexpr wchar_t kTitle[] = L"UwU-Compression Setup";
#endif

enum Id { ID_TEXT = 100, ID_LICENSE, ID_ME, ID_ALL, ID_DIR_TEXT, ID_DIR, ID_BROWSE, ID_THUMBS, ID_ASSOC, ID_MENU, ID_START, ID_DESKTOP, ID_NOTE,
          ID_SETTINGS, ID_WHAT, ID_BAR, ID_LAUNCH, ID_BACK, ID_NEXT, ID_COUNT };
enum Page { kWelcome, kOptions, kWork, kFinish, kConfirm };
constexpr UINT WM_PROGRESS = WM_APP + 1, WM_FINISHED = WM_APP + 2;
constexpr ULONG_PTR kFromChild = 0x55775502;

struct Outcome { std::wstring error, note; };  // empty error: success

HWND g_wnd, g_c[ID_COUNT];
Page g_page = kWelcome;
bool g_busy = false, g_failed = false, g_dirEdited = false, g_ownDirText = false;
std::wstring g_head, g_sub;
Installed g_me, g_all;

std::vector<PayloadFile> g_payload;

bool load_payload(std::wstring& err) {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(2), MAKEINTRESOURCEW(10));
    HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
    const void* p = h ? LockResource(h) : nullptr;
    if (p && payload_unpack(static_cast<const uint8_t*>(p), SizeofResource(nullptr, r), g_payload)) return true;
    err = L"This setup file is damaged. Please download it again.";
    return false;
}

std::wstring license_text() {
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(3), MAKEINTRESOURCEW(10));
    HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
    const char* p = h ? static_cast<const char*>(LockResource(h)) : nullptr;
    std::string out;
    for (DWORD i = 0, n = p ? SizeofResource(nullptr, r) : 0; i < n; ++i) {
        if (p[i] == '\r') continue;
        if (p[i] == '\n') out += '\r';
        out += p[i];
    }
    return to_wide(out);
}

// The codec is built for x86-64-v3 (AVX2, FMA, BMI): without them it would only crash.
std::wstring check_pc() {
    if (!__builtin_cpu_supports("x86-64-v3"))
        return L"This PC's processor is too old for UwU-Compression.\n\nIt needs AVX2, which most PCs made since about 2015 have.";
    return L"";
}
bool is_arm() {
    using Fn = BOOL(WINAPI*)(HANDLE, USHORT*, USHORT*);
    static auto fn = ui::sys<Fn>(L"kernel32.dll", "IsWow64Process2");
    USHORT a = 0, b = 0;
    return fn && fn(GetCurrentProcess(), &a, &b) && b == IMAGE_FILE_MACHINE_ARM64;
}

std::wstring leftover_note(const Leftovers& left, bool all) {
    if (left.files.empty()) return L"";
    std::wstring s = L"Some old files were still in use (usually by Explorer). They are deleted automatically at the next " + std::wstring(all ? L"restart." : L"sign-in.");
    if (!left.inside.empty()) s += L" One of them is still in the program folder.";
    return s;
}

Outcome work(const Options& o, bool settings, const Progress& say) {
    Outcome r;
    Leftovers left;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        if (kRemover) uninstall(o.allUsers, settings, say, left);
        else {
            say(2, L"Unpacking...");
            if (g_payload.empty() && !load_payload(r.error)) return r;
            install(o, g_payload, say, left);
        }
        r.note = leftover_note(left, o.allUsers);
    } catch (const InstallError& e) { r.error = e.text; }
    catch (const std::exception&) { r.error = L"There was not enough memory."; }
    CoUninitialize();
    return r;
}

// Entries of a single user would win over the ones for all users, so this user's own copy has to go.
void drop_user_copy() {
    if (find_installed(false).found) {
        Leftovers left;
        try { uninstall(false, false, [](int, const std::wstring&) {}, left); } catch (const InstallError&) {}
    } else {
        Undo u;
        try { reg_purge(u, HKEY_CURRENT_USER); } catch (const InstallError&) {}
    }
}

// ---- elevated copy ---------------------------------------------------------------------------------------

std::wstring arguments(const Options& o, bool settings) {
    std::wstring s = o.allUsers ? L" /ALLUSERS" : L"";
    if (kRemover) return s + (settings ? L" /SETTINGS" : L"");
    if (!(o.parts & kThumbs)) s += L" /NOTHUMBS";
    if (!(o.parts & kAssoc)) s += L" /NOASSOC";
    if (!(o.parts & kMenu)) s += L" /NOMENU";
    if (!(o.parts & kStart)) s += L" /NOSTARTMENU";
    if (o.parts & kDesktop) s += L" /DESKTOP";
    return s + L" \"/D=" + o.dir + L"\"";
}

void tell_parent(HWND parent, const std::wstring& s) {
    COPYDATASTRUCT c{kFromChild, DWORD(s.size() * 2), const_cast<wchar_t*>(s.data())};
    DWORD_PTR ok = 0;
    SendMessageTimeoutW(parent, WM_COPYDATA, 0, LPARAM(&c), SMTO_ABORTIFHUNG, 5000, &ok);
}

Outcome g_childResult;

Outcome run_elevated(const Options& o, bool settings) {
    const std::wstring me = module_path(nullptr), args = L"/ELEVATED=" + std::to_wstring(UINT_PTR(g_wnd)) + arguments(o, settings);
    g_childResult = {L"The installation stopped unexpectedly.", L""};
    SHELLEXECUTEINFOW x{};
    x.cbSize = sizeof(x);
    x.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    x.hwnd = g_wnd;
    x.lpVerb = L"runas";
    x.lpFile = me.c_str();
    x.lpParameters = args.c_str();
    x.nShow = SW_HIDE;
#ifdef UWU_TEST_HOOKS  // the shell does not work with redirected registry roots
    std::wstring cmd = L"\"" + me + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const bool started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    x.hProcess = pi.hProcess;
#else
    const bool started = ShellExecuteExW(&x);
#endif
    if (!started || !x.hProcess) {
        const DWORD e = GetLastError();
        return {e == ERROR_CANCELLED ? L"Windows did not give permission, so nothing was changed." : L"Cannot ask Windows for permission: " + win_error(e), L""};
    }
    WaitForSingleObject(x.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(x.hProcess, &code);
    CloseHandle(x.hProcess);
    if (code == 0) g_childResult.error.clear();
    return g_childResult;
}

// ---- window ----------------------------------------------------------------------------------------------

Options options_from_ui() {
    Options o;
    o.allUsers = ui::checked(g_c[ID_ALL]);
    o.dir = clean_dir(ui::text_of(g_c[ID_DIR]));
    o.parts = 0;
    for (auto [id, part] : {std::pair<int, DWORD>{ID_THUMBS, kThumbs}, {ID_ASSOC, kAssoc}, {ID_MENU, kMenu}, {ID_START, kStart}, {ID_DESKTOP, kDesktop}})
        if (ui::checked(g_c[id])) o.parts |= part;
    return o;
}

void set_dir(const std::wstring& d) {
    g_ownDirText = true;
    SetWindowTextW(g_c[ID_DIR], d.c_str());
    g_ownDirText = false;
}

// The shield tells the user that Windows will ask for permission.
void update_shield() {
    const bool all = kRemover ? g_all.found && !g_me.found : ui::checked(g_c[ID_ALL]);
    SendMessageW(g_c[ID_NEXT], BCM_SETSHIELD, 0, (g_page == kOptions || g_page == kConfirm) && all && !is_admin());
}

void scope_changed() {
    const bool all = ui::checked(g_c[ID_ALL]);
    if (!g_dirEdited) set_dir(all ? (g_all.found ? g_all.dir : default_dir(true)) : g_me.found ? g_me.dir : default_dir(false));
    std::wstring s = all ? L"Windows will ask for permission. This also lets Store apps such as Photos open .uwu files." : L"No administrator rights needed. Store apps such as Photos may not open .uwu files this way.";
    if (g_all.found) s = L"Already installed for everyone on this PC, so the update is for everyone too.";
    if (is_arm()) s += L" This PC has an ARM processor: thumbnails and other apps cannot show .uwu files, only the viewer and converter.";
    SetWindowTextW(g_c[ID_NOTE], s.c_str());
    update_shield();
}

void show_page(Page p) {
    g_page = p;
    static const std::vector<int> on[] = {
        {ID_TEXT, ID_LICENSE},
        {ID_ME, ID_ALL, ID_NOTE, ID_DIR_TEXT, ID_DIR, ID_BROWSE, ID_THUMBS, ID_ASSOC, ID_MENU, ID_START, ID_DESKTOP},
        {ID_WHAT, ID_BAR}, {ID_TEXT, ID_LAUNCH}, {ID_TEXT, ID_SETTINGS}};
    for (int i = ID_TEXT; i < ID_BACK; ++i) {
        bool show = std::find(on[p].begin(), on[p].end(), i) != on[p].end();
        if (i == ID_LAUNCH) show = show && !kRemover && !g_failed;
        ShowWindow(g_c[i], show ? SW_SHOWNA : SW_HIDE);
    }
    ShowWindow(g_c[ID_BACK], p == kOptions || (p == kFinish && g_failed) ? SW_SHOWNA : SW_HIDE);
    EnableWindow(g_c[ID_NEXT], p != kWork);
    EnableWindow(g_c[IDCANCEL], p != kWork);
    ShowWindow(g_c[IDCANCEL], p == kFinish ? SW_HIDE : SW_SHOWNA);
    const Installed& now = g_all.found ? g_all : g_me;
    switch (p) {
    case kWelcome:
        g_head = now.found ? L"Update UwU-Compression" : L"Install UwU-Compression";
        g_sub = L"Version " UWU_VERSION_W + (now.found ? L"  (installed now: " + now.version + L")" : std::wstring());
        SetWindowTextW(g_c[ID_TEXT], L"Adds a viewer and a converter for .uwu images, and lets Windows show them with thumbnails. "
                                     L"By continuing you accept this licence:");
        break;
    case kOptions: g_head = L"Choose what to install"; g_sub = L"The usual choices are already set."; break;
    case kWork: g_head = kRemover ? L"Removing..." : L"Installing..."; g_sub = L"This takes a few seconds."; break;
    case kConfirm:
        g_head = L"Remove UwU-Compression?";
        g_sub = L"Version " + now.version + (g_me.found || !g_all.found ? L"" : L", installed for all users");
        SetWindowTextW(g_c[ID_TEXT], (L"The viewer, the converter and the thumbnails for .uwu files will be removed from\r\n" + (g_me.found ? g_me.dir : g_all.dir) +
                                      L"\r\n\r\nYour images stay where they are. To open .uwu files later you need this program again, so convert files you "
                                      L"still need to PNG or JPG first.").c_str());
        break;
    case kFinish: break;  // set by finished()
    }
    SetWindowTextW(g_c[ID_NEXT], p == kWelcome ? L"&Next" : p == kOptions ? (now.found ? L"&Update" : L"&Install") : p == kConfirm ? L"&Remove" : p == kWork ? L"Please wait" : L"&Close");
    update_shield();
    if (p != kWork) SetFocus(p == kConfirm ? g_c[IDCANCEL] : g_c[ID_NEXT]);
    InvalidateRect(g_wnd, nullptr, TRUE);
}

void finished(Outcome* raw) {
    std::unique_ptr<Outcome> r(raw);
    g_busy = false;
    g_failed = !r->error.empty();
    if (g_failed) {
        g_head = kRemover ? L"UwU-Compression was not removed" : L"UwU-Compression was not installed";
        g_sub = L"Your PC is as it was before.";
        SetWindowTextW(g_c[ID_TEXT], r->error.c_str());
    } else {
        g_head = kRemover ? L"UwU-Compression was removed" : L"UwU-Compression is ready";
        g_sub = kRemover ? L"" : L"Version " UWU_VERSION_W;
        std::wstring s = kRemover ? L"Your images were not touched."
                                  : L"Double-click a .uwu file to view it. To convert images, open UwU Converter, or right-click an image and choose UwU "
                                    L"(on Windows 11: \"Show more options\" first).\r\n\r\nIf .uwu files still open with another program, right-click one and choose Open with.";
        if (!r->note.empty()) s += L"\r\n\r\n" + r->note;
        SetWindowTextW(g_c[ID_TEXT], s.c_str());
    }
    show_page(kFinish);
}

void start_work() {
    Options o = kRemover ? Options{} : options_from_ui();
    if (kRemover) o.allUsers = !g_me.found;
    else if (const std::wstring e = check_dir(o.dir); !e.empty()) { MessageBoxW(g_wnd, e.c_str(), kTitle, MB_ICONINFORMATION); return; }
    const bool settings = ui::checked(g_c[ID_SETTINGS]);
    g_busy = true;
    SendMessageW(g_c[ID_BAR], PBM_SETPOS, 0, 0);
    show_page(kWork);
    std::thread([=] {
        auto* r = new Outcome;
        if (o.allUsers && !is_admin()) {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            *r = run_elevated(o, settings);
            if (r->error.empty()) drop_user_copy();
            CoUninitialize();
        } else {
            *r = work(o, settings, [](int percent, const std::wstring& s) { PostMessageW(g_wnd, WM_PROGRESS, WPARAM(percent), LPARAM(new std::wstring(s))); });
            if (!kRemover && o.allUsers && r->error.empty()) drop_user_copy();
        }
        PostMessageW(g_wnd, WM_FINISHED, 0, LPARAM(r));
    }).detach();
}

void close_finished() {
    if (!kRemover && !g_failed && ui::checked(g_c[ID_LAUNCH])) {
        const std::wstring exe = options_from_ui().dir + L"\\uwu_converter.exe";
        // When setup itself was started as administrator, Explorer opens the program with normal rights instead.
        if (is_admin()) ShellExecuteW(nullptr, nullptr, L"explorer.exe", (L"\"" + exe + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
        else ShellExecuteW(nullptr, nullptr, exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    DestroyWindow(g_wnd);
}

void browse() {
    ComPtr<IFileOpenDialog> d;
    ComPtr<IShellItem> s;
    wchar_t* p = nullptr;
    DWORD f = 0;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) return;
    d->GetOptions(&f);
    d->SetOptions(f | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    d->SetTitle(L"Install in");
    if (FAILED(d->Show(g_wnd)) || FAILED(d->GetResult(s.put())) || FAILED(s->GetDisplayName(SIGDN_FILESYSPATH, &p))) return;
    std::wstring dir = clean_dir(p);
    CoTaskMemFree(p);
    if (_wcsicmp(name_of(dir).c_str(), L"UwU-Compression")) dir += (dir.back() == L'\\' ? L"" : L"\\") + std::wstring(L"UwU-Compression");
    g_dirEdited = true;
    set_dir(dir);
}

constexpr int kW = 620, kH = 470;

void layout() {
    using ui::S;
    auto put = [](int id, int x, int y, int w, int h) { SetWindowPos(g_c[id], nullptr, S(x), S(y), S(w), S(h), SWP_NOZORDER | SWP_NOACTIVATE); };
    const int M = 28, W = kW - 2 * M;
    put(ID_TEXT, M, 100, W, g_page == kWelcome && !kRemover ? 40 : 190);
    put(ID_LICENSE, M, 146, W, 250);
    put(ID_ME, M, 98, W, 24);
    put(ID_ALL, M, 122, W, 24);
    put(ID_NOTE, M + 18, 149, W - 18, 34);
    put(ID_DIR_TEXT, M, 194, 60, 20);
    put(ID_DIR, M + 62, 191, W - 62 - 98, 24);
    put(ID_BROWSE, kW - M - 90, 190, 90, 26);
    put(ID_THUMBS, M, 236, W, 26);
    put(ID_ASSOC, M, 262, W, 26);
    put(ID_MENU, M, 288, W, 26);
    put(ID_START, M, 314, W, 26);
    put(ID_DESKTOP, M, 340, W, 26);
    put(ID_WHAT, M, 180, W, 20);
    put(ID_BAR, M, 206, W, 8);
    put(ID_LAUNCH, M, 300, W, 26);
    put(ID_SETTINGS, M, 300, W, 26);
    put(IDCANCEL, kW - M - 130 - 108, kH - 46, 100, 32);
    put(ID_NEXT, kW - M - 122, kH - 46, 122, 32);
    // Back sits left of Cancel, and in its place when there is no Cancel.
    put(ID_BACK, kW - M - 130 - 108 - (g_page == kFinish ? 0 : 108), kH - 46, 100, 32);
}

void create_controls() {
    auto add = [](int id, const wchar_t* cls, const wchar_t* text, DWORD style) { g_c[id] = ui::add(g_wnd, cls, text, style, id); };
    const DWORD chk = WS_TABSTOP | BS_AUTOCHECKBOX;
    add(ID_TEXT, WC_STATICW, L"", SS_NOPREFIX);
    add(ID_LICENSE, WC_EDITW, L"", WS_TABSTOP | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY);
    add(ID_ME, WC_BUTTONW, L"Only for &me", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON);
    add(ID_ALL, WC_BUTTONW, L"For &everyone on this PC", BS_AUTORADIOBUTTON);
    add(ID_NOTE, WC_STATICW, L"", WS_GROUP | SS_NOPREFIX);
    add(ID_DIR_TEXT, WC_STATICW, L"&Folder:", 0);
    add(ID_DIR, WC_EDITW, L"", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL);
    add(ID_BROWSE, WC_BUTTONW, L"B&rowse...", WS_TABSTOP);
    add(ID_THUMBS, WC_BUTTONW, L"&Thumbnails, preview pane and support in other Windows apps", chk);
    add(ID_ASSOC, WC_BUTTONW, L"&Open .uwu files with UwU Viewer", chk);
    add(ID_MENU, WC_BUTTONW, L"&Right-click menu to convert images (PNG, JPG and others keep their own programs)", chk);
    add(ID_START, WC_BUTTONW, L"&Start menu entries", chk);
    add(ID_DESKTOP, WC_BUTTONW, L"&Desktop shortcut for the converter", chk);
    add(ID_SETTINGS, WC_BUTTONW, L"Also forget the &settings of the converter", chk);
    add(ID_WHAT, WC_STATICW, L"", SS_NOPREFIX | SS_ENDELLIPSIS);
    add(ID_BAR, PROGRESS_CLASSW, L"", 0);
    add(ID_LAUNCH, WC_BUTTONW, L"&Open UwU Converter now", chk);
    add(ID_BACK, WC_BUTTONW, L"&Back", WS_TABSTOP | WS_GROUP);
    add(ID_NEXT, WC_BUTTONW, L"&Next", WS_TABSTOP | BS_DEFPUSHBUTTON);
    add(IDCANCEL, WC_BUTTONW, L"Cancel", WS_TABSTOP);
    SetWindowTextW(g_c[ID_LICENSE], license_text().c_str());
    const DWORD parts = g_all.found ? g_all.parts : g_me.parts;
    for (auto [id, part] : {std::pair<int, DWORD>{ID_THUMBS, kThumbs}, {ID_ASSOC, kAssoc}, {ID_MENU, kMenu}, {ID_START, kStart}, {ID_DESKTOP, kDesktop}})
        ui::check(g_c[id], parts & part);
    ui::check(g_c[g_all.found ? ID_ALL : ID_ME], true);
    if (g_all.found) EnableWindow(g_c[ID_ME], FALSE);  // two installations would get in each other's way
    if (is_arm()) { ui::check(g_c[ID_THUMBS], false); EnableWindow(g_c[ID_THUMBS], FALSE); }
    ui::check(g_c[ID_LAUNCH], !kRemover);
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        g_wnd = h;
        ui::load_theme();
        ui::theme_window(h);
        ui::set_dpi(h);
        create_controls();
        scope_changed();
        show_page(kRemover ? kConfirm : kWelcome);
        return 0;
    case WM_SIZE: layout(); return 0;
    case WM_DPICHANGED: {
        const RECT* r = reinterpret_cast<RECT*>(l);
        ui::set_dpi(h, LOWORD(w));
        for (HWND c : g_c) if (c) SendMessageW(c, WM_SETFONT, WPARAM(ui::font), TRUE);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (l && !wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet")) ui::refresh_theme(h);
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        RECT rc{};
        GetClientRect(h, &rc);
        FillRect(dc, &rc, ui::t.bgBrush);
        RECT top{0, 0, rc.right, ui::S(80)}, line{0, ui::S(80), rc.right, ui::S(80) + 1};
        FillRect(dc, &top, ui::t.fieldBrush);
        FillRect(dc, &line, ui::t.lineBrush);
        const int is = ui::S(48);
        if (HICON ic = ui::app_icon(is)) { DrawIconEx(dc, ui::S(28), ui::S(16), ic, is, is, 0, nullptr, DI_NORMAL); DestroyIcon(ic); }
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, g_page == kFinish && g_failed ? ui::t.bad : ui::t.text);
        HGDIOBJ old = SelectObject(dc, ui::fontTitle);
        RECT a{ui::S(92), ui::S(14), rc.right - ui::S(16), ui::S(46)}, b{ui::S(92), ui::S(46), rc.right - ui::S(16), ui::S(68)};
        if (g_sub.empty()) a.bottom = ui::S(66);
        DrawTextW(dc, g_head.c_str(), -1, &a, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, ui::font);
        SetTextColor(dc, ui::t.dim);
        DrawTextW(dc, g_sub.c_str(), -1, &b, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, old);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(l) == g_c[ID_NOTE]) {
            ui::ctl_color(m, w);
            SetTextColor(reinterpret_cast<HDC>(w), ui::t.dim);
            return LRESULT(ui::t.bgBrush);
        }
        return ui::ctl_color(m, w);
    case WM_CTLCOLOREDIT: case WM_CTLCOLORBTN: return ui::ctl_color(m, w);
    case WM_NOTIFY:
        if (reinterpret_cast<NMHDR*>(l)->code == NM_CUSTOMDRAW) {
            // The shield is only drawn by Windows' own button, so the accent colour steps aside for it.
            const bool shield = ((g_page == kOptions && ui::checked(g_c[ID_ALL])) || (g_page == kConfirm && !g_me.found)) && !is_admin();
            return ui::draw_button(reinterpret_cast<NMCUSTOMDRAW*>(l), shield ? nullptr : g_c[ID_NEXT]);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_ME: case ID_ALL: scope_changed(); InvalidateRect(g_c[ID_NEXT], nullptr, TRUE); break;
        case ID_DIR: if (HIWORD(w) == EN_CHANGE && !g_ownDirText) g_dirEdited = true; break;
        case ID_BROWSE: browse(); break;
        case ID_BACK: show_page(g_page == kFinish ? (kRemover ? kConfirm : kOptions) : kWelcome); layout(); break;
        case ID_NEXT:
            if (g_page == kWelcome) { show_page(kOptions); layout(); }
            else if (g_page == kFinish) close_finished();
            else if (g_page != kWork) { start_work(); layout(); }
            break;
        case IDCANCEL: SendMessageW(h, WM_CLOSE, 0, 0); break;
        }
        return 0;
    case WM_COPYDATA: {  // from the elevated copy: "P<percent>\t<text>", "E<error>" or "N<note>"
        auto* c = reinterpret_cast<COPYDATASTRUCT*>(l);
        if (!g_busy || c->dwData != kFromChild || c->cbData < 2) return FALSE;
        const std::wstring s(static_cast<const wchar_t*>(c->lpData), c->cbData / 2);
        if (s[0] == L'P') {
            const size_t t = s.find(L'\t');
            SendMessageW(g_c[ID_BAR], PBM_SETPOS, WPARAM(_wtoi(s.c_str() + 1)), 0);
            if (t != std::wstring::npos) SetWindowTextW(g_c[ID_WHAT], s.c_str() + t + 1);
        } else if (s[0] == L'E') g_childResult.error = s.substr(1);
        else if (s[0] == L'N') g_childResult.note = s.substr(1);
        return TRUE;
    }
    case WM_PROGRESS: {
        std::unique_ptr<std::wstring> s(reinterpret_cast<std::wstring*>(l));
        SendMessageW(g_c[ID_BAR], PBM_SETPOS, w, 0);
        SetWindowTextW(g_c[ID_WHAT], s->c_str());
        return 0;
    }
    case WM_FINISHED: finished(reinterpret_cast<Outcome*>(l)); layout(); return 0;
    case WM_CLOSE:
        if (g_busy) return 0;  // it takes seconds, and stopping halfway helps nobody
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void print(const std::wstring& s) {
    DWORD n = 0;
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if ((!h || h == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS)) h = GetStdHandle(STD_ERROR_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    if (!WriteConsoleW(h, (s + L"\r\n").c_str(), DWORD(s.size() + 2), &n, nullptr)) {
        const std::string u = to_utf8(s + L"\r\n");
        WriteFile(h, u.data(), DWORD(u.size()), &n, nullptr);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int show) {
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);  // never load DLLs lying next to this file
#ifdef UWU_TEST_HOOKS
    // Both registry roots go to a test key. HKCU is redirected last, because the test key itself lives there.
    ui::load_theme();
    const DWORD light = !ui::t.dark;
    HKEY user = nullptr, machine = nullptr;
    RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\UwUSetupTest\\HKCU", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &user, nullptr);
    RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\UwUSetupTest\\HKLM", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &machine, nullptr);
    RegSetKeyValueW(user, ui::kThemeKey, L"AppsUseLightTheme", REG_DWORD, &light, sizeof(light));
    if (RegOverridePredefKey(HKEY_LOCAL_MACHINE, machine) || RegOverridePredefKey(HKEY_CURRENT_USER, user)) return 99;
#endif
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Options o;
    bool silent = false, settings = false, bad = false;
    DWORD drop = 0, extra = 0;
    HWND parent = nullptr;
    std::wstring dir;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        auto is = [&](const wchar_t* s) { return !_wcsicmp(a.c_str(), s); };
        if (is(L"/S")) silent = true;
        else if (is(L"/ALLUSERS")) o.allUsers = true;
        else if (is(L"/SETTINGS")) settings = true;
        else if (is(L"/NOTHUMBS")) drop |= kThumbs;
        else if (is(L"/NOASSOC")) drop |= kAssoc;
        else if (is(L"/NOMENU")) drop |= kMenu;
        else if (is(L"/NOSTARTMENU")) drop |= kStart;
        else if (is(L"/DESKTOP")) extra |= kDesktop;
        else if (!_wcsnicmp(a.c_str(), L"/D=", 3)) {
            dir = a.substr(3);
            while (i + 1 < argc && argv[i + 1][0] != L'/') dir += L" " + std::wstring(argv[++i]);  // unquoted path with spaces
        } else if (!_wcsnicmp(a.c_str(), L"/ELEVATED=", 10)) {
            parent = reinterpret_cast<HWND>(UINT_PTR(_wcstoui64(a.c_str() + 10, nullptr, 10)));
#ifdef UWU_TEST_HOOKS
            _wputenv(L"UWU_TEST_ASK=");
#endif
        }
        else if (is(L"/uninstall") && !kRemover) {
            // Hands over to the uninstaller of the installed version.
            const Installed i2 = find_installed(o.allUsers || !find_installed(false).found);
            const std::wstring exe = i2.dir + L"\\uninstall.exe";
            if (!i2.found || !is_file(exe)) { print(L"UwU-Compression is not installed."); return 1; }
            std::wstring cmd = L"\"" + exe + L"\"";
            for (int k = 1; k < argc; ++k) if (_wcsicmp(argv[k], L"/uninstall")) cmd += std::wstring(L" ") + argv[k];
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            DWORD code = 1;
            if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return 1;
            WaitForSingleObject(pi.hProcess, INFINITE);
            GetExitCodeProcess(pi.hProcess, &code);
            return int(code);
        } else { print(L"Unknown option " + a); bad = true; }
    }
    if (bad) return 2;
    g_me = find_installed(false);
    g_all = find_installed(true);
    CreateMutexW(nullptr, FALSE, L"Local\\UwUSetupRunning");
    const bool second = GetLastError() == ERROR_ALREADY_EXISTS && !parent;

    if (silent || parent) {
        std::wstring e = kRemover ? L"" : check_pc();
        if (second) e = L"Another UwU-Compression setup is running.";
        // Without /ALLUSERS an existing installation is updated or removed where it is.
        if (!o.allUsers && !g_me.found && g_all.found) o.allUsers = true;
        const Installed& now = o.allUsers ? g_all : g_me;
        if (e.empty() && o.allUsers && !is_admin()) { print(L"Administrator rights are needed."); return ERROR_ELEVATION_REQUIRED; }
        o.dir = !dir.empty() ? clean_dir(dir) : now.found ? now.dir : default_dir(o.allUsers);
        o.parts = ((now.found && !parent ? now.parts : DWORD(kDefaultParts)) & ~drop) | extra;
        if (is_arm()) o.parts &= ~DWORD(kThumbs);
        Outcome r{e, L""};
        if (e.empty()) r = work(o, settings, [&](int p, const std::wstring& s) { if (parent) tell_parent(parent, L"P" + std::to_wstring(p) + L"\t" + s); });
        if (r.error.empty() && !kRemover && silent && o.allUsers) drop_user_copy();
        if (parent) {
            if (!r.error.empty()) tell_parent(parent, L"E" + r.error);
            if (!r.note.empty()) tell_parent(parent, L"N" + r.note);
        } else if (!r.error.empty() || !r.note.empty()) print(r.error.empty() ? r.note : r.error);
        return r.error.empty() ? 0 : 1;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    std::wstring stop = kRemover ? (g_me.found || g_all.found ? L"" : L"UwU-Compression is not installed.") : check_pc();
    if (second) stop = L"Another UwU-Compression setup is already open.";
    if (!stop.empty()) { MessageBoxW(nullptr, stop.c_str(), kTitle, MB_ICONINFORMATION); return 1; }
    if (kRemover && o.allUsers) g_me = {};  // both can exist; the entry in Settings says which one is meant
    if (!ui::main_window(L"UwuSetupWnd", kTitle, wnd_proc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, kW, kH)) return 1;
    if (!dir.empty()) { g_dirEdited = true; set_dir(clean_dir(dir)); }
    ShowWindow(g_wnd, show);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
