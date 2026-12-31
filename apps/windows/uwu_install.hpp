#pragma once
// Installing and removing: files, shortcuts and registry, with an undo log. No user interface here.
// Every step records how to undo it; when a step fails, everything is put back in reverse order.
#include "uwu_core.hpp"
#include "uwu_payload.hpp"
#include "uwu_reg.hpp"

#include <shlobj.h>
#include <shobjidl.h>

#include <functional>

namespace uwu {

struct InstallError { std::wstring text; };

enum Part : DWORD { kThumbs = 1, kAssoc = 2, kMenu = 4, kStart = 8, kDesktop = 16, kAllParts = 31, kDefaultParts = kThumbs | kAssoc | kMenu | kStart };

struct Options {
    bool allUsers = false;
    std::wstring dir;
    DWORD parts = kDefaultParts;
};

struct Installed {  // what the "Installed apps" entry says
    bool found = false;
    std::wstring dir, version;
    DWORD parts = kDefaultParts;
    DWORD ownDirs = 0;  // how many folders setup created: the program folder and maybe its parents
    std::vector<std::wstring> files, links;
};

using Progress = std::function<void(int percent, const std::wstring& what)>;

inline const std::wstring kUninstallKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\UwU-Compression";
inline HKEY root_of(bool all) { return all ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER; }

inline bool is_admin() {
#ifdef UWU_TEST_HOOKS
    return !_wgetenv(L"UWU_TEST_ASK");  // both registry roots are redirected to a test key
#else
    BOOL yes = FALSE;
    PSID sid = nullptr;
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &sid)) {
        CheckTokenMembership(nullptr, sid, &yes);
        FreeSid(sid);
    }
    return yes;
#endif
}

inline std::wstring folder(const KNOWNFOLDERID& id) {
#ifdef UWU_TEST_HOOKS
    const wchar_t* t = _wgetenv(L"UWU_TEST_ROOT");
    const wchar_t* n = id == FOLDERID_Programs ? L"Start menu" : id == FOLDERID_CommonPrograms ? L"Start menu all" : id == FOLDERID_Desktop ? L"Desktop"
                     : id == FOLDERID_PublicDesktop ? L"Desktop all" : id == FOLDERID_ProgramFiles ? L"Program Files" : L"Programs";
    return std::wstring(t ? t : L"C:\\UWU_TEST_ROOT_missing") + L"\\" + n;
#else
    wchar_t* p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
#endif
}

inline std::wstring default_dir(bool all) { return folder(all ? FOLDERID_ProgramFiles : FOLDERID_UserProgramFiles) + L"\\UwU-Compression"; }

inline std::wstring temp_dir() {
    wchar_t b[MAX_PATH + 2]{};
    GetTempPathW(MAX_PATH + 1, b);
    std::wstring s = b;
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    return s;
}

// ---- registry with undo ----------------------------------------------------------------------------------

struct RegTree {
    std::vector<std::wstring> keys;  // parents first
    std::vector<RegValue> values;
};

inline void reg_capture(HKEY root, const std::wstring& key, RegTree& t) {
    HKEY k = nullptr;
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ | KEY_WOW64_64KEY, &k)) return;
    t.keys.push_back(key);
    std::vector<wchar_t> name(16384);
    std::vector<std::wstring> subs;
    for (DWORD i = 0;; ++i) {
        DWORD n = DWORD(name.size()), type = 0, bytes = 0;
        if (RegEnumValueW(k, i, name.data(), &n, nullptr, &type, nullptr, &bytes)) break;
        RegValue v{key, std::wstring(name.data(), n), type, {}};
        if (reg_read(root, key, v.name, v.type, v.data)) t.values.push_back(std::move(v));
    }
    for (DWORD i = 0;; ++i) {
        DWORD n = DWORD(name.size());
        if (RegEnumKeyExW(k, i, name.data(), &n, nullptr, nullptr, nullptr, nullptr)) break;
        subs.push_back(key + L"\\" + std::wstring(name.data(), n));
    }
    RegCloseKey(k);
    for (auto& s : subs) reg_capture(root, s, t);
}

inline std::vector<uint8_t> multi_sz(const std::vector<std::wstring>& v) {
    std::wstring s;
    for (auto& x : v) s += x + L'\0';
    s += L'\0';
    auto* b = reinterpret_cast<const uint8_t*>(s.data());
    return {b, b + s.size() * 2};
}
inline std::vector<std::wstring> multi_sz(HKEY root, const std::wstring& key, const wchar_t* name) {
    DWORD type = 0;
    std::vector<uint8_t> d;
    std::vector<std::wstring> v;
    if (!reg_read(root, key, name, type, d) || type != REG_MULTI_SZ) return v;
    const std::wstring s(reinterpret_cast<const wchar_t*>(d.data()), d.size() / 2);
    for (size_t i = 0, e; i < s.size() && (e = s.find(L'\0', i)) != std::wstring::npos && e > i; i = e + 1) v.push_back(s.substr(i, e - i));
    return v;
}

class Undo {
public:
    std::vector<std::function<void()>> steps;
    void add(std::function<void()> f) { steps.push_back(std::move(f)); }
    void roll_back() {
        for (auto i = steps.rbegin(); i != steps.rend(); ++i) (*i)();
        steps.clear();
    }

    void reg_set(HKEY root, const RegValue& v) {
        // Remember the topmost key that does not exist yet, so that undo leaves no empty keys.
        std::wstring made;
        for (std::wstring k = v.key; !reg_key_exists(root, k);) {
            made = k;
            const size_t p = k.rfind(L'\\');
            if (p == std::wstring::npos) break;
            k.resize(p);
        }
        RegValue old{v.key, v.name, 0, {}};
        const bool had = reg_read(root, v.key, v.name, old.type, old.data);
        add([=] {
            if (!made.empty()) RegDeleteTreeW(root, made.c_str());
            else if (had) reg_write(root, old);
            else reg_delete_value(root, v.key, v.name);
        });
        if (const LSTATUS e = reg_write(root, v)) throw InstallError{L"Cannot write to the Windows registry (" + v.key + L"): " + win_error(DWORD(e))};
    }
    void reg_drop_value(HKEY root, const std::wstring& key, const std::wstring& name) {
        RegValue old{key, name, 0, {}};
        if (!reg_read(root, key, name, old.type, old.data)) return;
        add([=] { reg_write(root, old); });
        reg_delete_value(root, key, name);
    }
    void reg_drop_tree(HKEY root, const std::wstring& key) {
        RegTree t;
        reg_capture(root, key, t);
        if (t.keys.empty()) return;
        add([=] {
            for (auto& k : t.keys) {
                HKEY h = nullptr;
                if (!RegCreateKeyExW(root, k.c_str(), 0, nullptr, 0, KEY_WRITE | KEY_WOW64_64KEY, nullptr, &h, nullptr)) RegCloseKey(h);
            }
            for (auto& v : t.values) reg_write(root, v);
        });
        if (const LSTATUS e = RegDeleteTreeW(root, key.c_str())) throw InstallError{L"Cannot remove an old registry key (" + key + L"): " + win_error(DWORD(e))};
    }
    void reg_drop_empty(HKEY root, std::wstring key) {  // this key and its parents, while they are empty
        while (key.size() > kCls.size() && reg_key_empty(root, key)) {
            reg_drop_tree(root, key);
            key = dir_of(key);
        }
    }
};

// Values under names that other programs may use as well. We only ever remove our own data from them,
// and give back what another program had there before.
struct SharedValue { std::wstring key; const wchar_t* name; const wchar_t* ours; };
inline std::vector<SharedValue> shared_values() {
    const std::wstring ext = kCls + L".uwu", sfa = kCls + L"SystemFileAssociations\\.uwu";
    return {{ext, L"", kProgId.c_str()}, {ext, L"Content Type", L"image/x-uwu"}, {ext, L"PerceivedType", L"image"},
            {ext + kThumbHandler, L"", kThumbClsid.c_str()}, {sfa, L"Content Type", L"image/x-uwu"}, {sfa, L"PerceivedType", L"image"},
            {sfa + kThumbHandler, L"", kThumbClsid.c_str()}};
}

// Removes every registry entry of this program (any version) except the "Installed apps" entry.
inline void reg_purge(Undo& u, HKEY root) {
    for (const std::wstring& k : {kCls + L"CLSID\\" + kDecoderClsid, kCls + L"CLSID\\" + kThumbClsid, kCls + kWicDecoderInstance, kCls + kProgId,
                                  kCls + L"Applications\\uwu_view.exe", kAppKey + L"\\Capabilities"}) {
        u.reg_drop_tree(root, k);
        u.reg_drop_empty(root, dir_of(k));
    }
    if (reg_key_empty(root, kAppKey)) u.reg_drop_tree(root, kAppKey);
    u.reg_drop_value(root, L"Software\\RegisteredApplications", L"UwU-Compression");
    for (const wchar_t* e : {L".png", L".jpg", L".jpeg", L".bmp", L".tga", L".ppm", L".uwu"}) {
        const std::wstring k = kCls + L"SystemFileAssociations\\" + e + L"\\shell\\UwU";
        u.reg_drop_tree(root, k);
        u.reg_drop_empty(root, dir_of(k));
    }
    u.reg_drop_value(root, kCls + L".uwu\\OpenWithProgids", kProgId);
    u.reg_drop_empty(root, kCls + L".uwu\\OpenWithProgids");
    for (auto& s : shared_values()) {
        if (!_wcsicmp(reg_string(root, s.key, s.name).c_str(), s.ours)) u.reg_drop_value(root, s.key, s.name);
        u.reg_drop_empty(root, s.key);
    }
}

inline Installed find_installed(bool all) {
    HKEY r = root_of(all);
    Installed i;
    i.dir = reg_string(r, kUninstallKey, L"InstallLocation");
    i.found = !i.dir.empty();
    i.version = reg_string(r, kUninstallKey, L"DisplayVersion");
    DWORD t = 0;
    std::vector<uint8_t> d;
    if (reg_read(r, kUninstallKey, L"Parts", t, d) && d.size() == 4) i.parts = le32(d.data()) & kAllParts;
    if (reg_read(r, kUninstallKey, L"OwnFolders", t, d) && d.size() == 4) i.ownDirs = std::min<DWORD>(le32(d.data()), 20);
    // Only plain names: this list decides what gets deleted.
    for (auto& f : multi_sz(r, kUninstallKey, L"Files")) if (f.find_first_of(L"\\/:") == std::wstring::npos && f != L"." && f != L"..") i.files.push_back(f);
    for (auto& f : multi_sz(r, kUninstallKey, L"Shortcuts")) if (ext_of(f) == L".lnk") i.links.push_back(f);
    return i;
}

// ---- files -----------------------------------------------------------------------------------------------

inline bool exists(const std::wstring& p) { return GetFileAttributesW(lp(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

#ifdef UWU_TEST_HOOKS
inline void test_fail(const wchar_t* where) {  // makes one step fail, to test that everything is put back
    const wchar_t* e = _wgetenv(L"UWU_TEST_FAIL");
    if (e && !wcscmp(e, where)) throw InstallError{std::wstring(L"Test failure at ") + where};
}
#else
inline void test_fail(const wchar_t*) {}
#endif

// Windows lets a program or DLL that is in use be renamed but not deleted. Such leftovers are moved to the
// temporary folder when possible and are deleted at the next restart (or sign-in, without admin rights).
class Leftovers {
public:
    std::vector<std::wstring> files, inside;  // `inside`: could not leave the install folder
    void remove(const std::wstring& p) {
        SetFileAttributesW(lp(p).c_str(), FILE_ATTRIBUTE_NORMAL);
        if (DeleteFileW(lp(p).c_str()) || !exists(p)) return;
        const std::wstring to = temp_dir() + L"\\uwu-old-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(files.size()) + L".tmp";
        const bool moved = MoveFileExW(lp(p).c_str(), to.c_str(), 0);
        files.push_back(moved ? to : p);
        if (!moved) inside.push_back(p);
    }
    void schedule(bool all) const {
        if (files.empty()) return;
        bool left = false;
        for (auto& f : files) if (!all || !is_admin() || !MoveFileExW(lp(f).c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) left = true;
        if (!left) return;
        // RunOnce commands are limited to 260 characters, so one command with a pattern handles all of them.
        const std::wstring cmd = L"cmd.exe /d /c del /f /q \"" + temp_dir() + L"\\uwu-old-*.tmp\"";
        if (cmd.size() < 260) RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce", L"UwU-Compression cleanup", REG_SZ, cmd.c_str(), DWORD(cmd.size() + 1) * 2);
    }
};

// Only folders that setup created, and only while they are empty.
inline void remove_dirs(const Installed& i) {
    std::wstring d = i.dir;
    for (DWORD k = 0; k < i.ownDirs && RemoveDirectoryW(lp(d).c_str()); ++k) d = dir_of(d);
}

// Files of an interrupted or still loaded earlier version; the names are only used by this program.
inline void sweep(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(lp(dir + L"\\~uwu-*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(lp(dir + L"\\" + fd.cFileName).c_str());
    while (FindNextFileW(h, &fd));
    FindClose(h);
}

inline void write_new(const std::wstring& path, const Bytes& data) {
    HANDLE h = CreateFileW(lp(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD n = 0, e = 0;
    if (h == INVALID_HANDLE_VALUE) e = GetLastError();
    else {
        if (!WriteFile(h, data.data(), DWORD(data.size()), &n, nullptr) || n != data.size() || !FlushFileBuffers(h)) e = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
        CloseHandle(h);
    }
    if (e) throw InstallError{L"Cannot write to " + dir_of(path) + L": " + win_error(e)};
}

inline void make_link(const std::wstring& link, const std::wstring& target, const wchar_t* about) {
    ComPtr<IShellLinkW> s;
    ComPtr<IPersistFile> f;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(s.put()));
    if (SUCCEEDED(hr)) hr = s->SetPath(target.c_str());
    if (SUCCEEDED(hr)) hr = s->SetWorkingDirectory(dir_of(target).c_str());
    if (SUCCEEDED(hr)) hr = s->SetDescription(about);
    if (SUCCEEDED(hr)) hr = s->QueryInterface(IID_PPV_ARGS(f.put()));
    if (SUCCEEDED(hr)) hr = f->Save(link.c_str(), TRUE);
    if (FAILED(hr)) throw InstallError{L"Cannot create the shortcut " + link + L": " + win_error(DWORD(hr))};
}

// ---- install ---------------------------------------------------------------------------------------------

inline std::wstring check_dir(const std::wstring& dir) {  // empty: fine
    if (dir.size() < 4 || dir[1] != L':' || dir[2] != L'\\') return L"Please choose a folder on a drive of this PC, such as D:\\Apps\\UwU-Compression.";
    if (dir.size() > 150) return L"This folder path is too long. Please choose a shorter one.";
    // Windows allows %, but shortcuts and the registry would read %NAME% as a variable.
    if (dir.find_first_of(L"\"*?<>|\t\n;%") != std::wstring::npos || dir.find(L':', 2) != std::wstring::npos) return L"The folder name contains a character that does not work here: * ? < > | \" : ; %";
    if (GetDriveTypeW(dir.substr(0, 3).c_str()) == DRIVE_REMOTE) return L"Windows does not load thumbnails from a network drive. Please choose a folder on this PC.";
    return L"";
}

inline std::wstring clean_dir(std::wstring d) {
    while (!d.empty() && wcschr(L" \"", d.back())) d.pop_back();
    while (!d.empty() && wcschr(L" \"", d.front())) d.erase(0, 1);
    if (d.size() > 2 && !PathIsRelativeW(d.c_str())) d = full_path(d);
    while (d.size() > 3 && d.back() == L'\\') d.pop_back();
    return d;
}



// Installs or updates. Throws InstallError after putting everything back.
inline void install(const Options& o, const std::vector<PayloadFile>& payload, const Progress& say, Leftovers& left) {
    HKEY root = root_of(o.allUsers);
    if (const std::wstring e = check_dir(o.dir); !e.empty()) throw InstallError{e};
    if (o.allUsers && !is_admin()) throw InstallError{L"Installing for all users needs administrator rights."};
    const Installed old = find_installed(o.allUsers);
    if (!o.allUsers && find_installed(true).found) throw InstallError{L"UwU-Compression is already installed for all users of this PC. Update that installation, or remove it first."};
    const bool same = old.found && !_wcsicmp(old.dir.c_str(), o.dir.c_str());

    Undo undo;
    std::vector<std::wstring> aside, links;
    const std::wstring tag = std::to_wstring(GetTickCount64());
    try {
        say(5, L"Checking the folder...");
        uint64_t total = 0;
        for (auto& f : payload) total += f.data.size();
        auto was_ours = [&](const std::wstring& n) {
            for (auto& x : old.files) if (same && !_wcsicmp(x.c_str(), n.c_str())) return true;
            return false;
        };
        for (auto& f : payload)
            if (exists(o.dir + L"\\" + f.name) && !was_ours(f.name))
                throw InstallError{o.dir + L" already contains another file named " + f.name + L". Please choose another folder."};

        // Create missing folders one by one, so that undo removes only those.
        std::vector<std::wstring> need;
        for (std::wstring d = o.dir; d.size() > 3 && !is_dir(d); d = dir_of(d)) need.push_back(d);
        for (auto d = need.rbegin(); d != need.rend(); ++d) {
            if (!CreateDirectoryW(lp(*d).c_str(), nullptr)) throw InstallError{L"Cannot create the folder " + *d + L": " + win_error(GetLastError())};
            undo.add([p = *d] { RemoveDirectoryW(lp(p).c_str()); });
        }
        sweep(o.dir);
        ULARGE_INTEGER space{};
        if (GetDiskFreeSpaceExW(o.dir.c_str(), &space, nullptr, nullptr) && space.QuadPart < total + (8u << 20))
            throw InstallError{L"There is not enough free space. " + std::to_wstring((total >> 20) + 8) + L" MB are needed."};

        // Write all new files under temporary names first; the short switch-over comes after that.
        int k = 0;
        for (auto& f : payload) {
            say(10 + 40 * k++ / int(payload.size()), L"Copying " + f.name + L"...");
            const std::wstring tmp = o.dir + L"\\~uwu-new-" + tag + L"-" + f.name;
            undo.add([tmp] { DeleteFileW(lp(tmp).c_str()); });
            write_new(tmp, f.data);
        }
        test_fail(L"copy");
        say(55, L"Switching to the new version...");
        auto set_aside = [&](const std::wstring& p) {
            if (!exists(p)) return;
            const std::wstring to = dir_of(p) + L"\\~uwu-old-" + tag + L"-" + name_of(p);
            if (!MoveFileExW(lp(p).c_str(), lp(to).c_str(), 0)) throw InstallError{L"Cannot replace " + p + L": " + win_error(GetLastError())};
            undo.add([=] { MoveFileExW(lp(to).c_str(), lp(p).c_str(), 0); });
            aside.push_back(to);
        };
        for (auto& f : old.files) set_aside(old.dir + L"\\" + f);
        for (auto& l : old.links) set_aside(l);
        test_fail(L"aside");
        std::vector<std::wstring> names;
        for (auto& f : payload) {
            const std::wstring to = o.dir + L"\\" + f.name;
            if (!MoveFileExW(lp(o.dir + L"\\~uwu-new-" + tag + L"-" + f.name).c_str(), lp(to).c_str(), 0)) throw InstallError{L"Cannot create " + to + L": " + win_error(GetLastError())};
            undo.add([to] { DeleteFileW(lp(to).c_str()); });
            names.push_back(f.name);
        }
        test_fail(L"files");

        say(70, L"Creating shortcuts...");
        auto link = [&](const std::wstring& where, const wchar_t* name, const wchar_t* exe, const wchar_t* about) {
            const std::wstring p = where + L"\\" + name + L".lnk";
            if (exists(p)) set_aside(p);
            undo.add([p] { DeleteFileW(lp(p).c_str()); });
            links.push_back(p);
            make_link(p, o.dir + L"\\" + exe, about);
        };
        if (o.parts & kStart) {
            const std::wstring s = folder(o.allUsers ? FOLDERID_CommonPrograms : FOLDERID_Programs);
            link(s, L"UwU Viewer", L"uwu_view.exe", L"Shows .uwu images");
            link(s, L"UwU Converter", L"uwu_converter.exe", L"Converts images to and from .uwu");
        }
        if (o.parts & kDesktop) link(folder(o.allUsers ? FOLDERID_PublicDesktop : FOLDERID_Desktop), L"UwU Converter", L"uwu_converter.exe", L"Converts images to and from .uwu");
        test_fail(L"links");

        say(80, L"Registering the file type...");
        // What another program had in the shared places before our first installation.
        std::vector<RegValue> prev;
        int n = 0;
        for (auto& s : shared_values()) {
            const std::wstring name = L"Previous" + std::to_wstring(n++);
            std::wstring v = reg_string(root, s.key, s.name);
            if (v.empty() || !_wcsicmp(v.c_str(), s.ours)) v = reg_string(root, kUninstallKey, name);
            if (!v.empty()) { RegList l; l.sz(kUninstallKey, name.c_str(), v); prev.push_back(l.v[0]); }
        }
        reg_purge(undo, root);
        if (o.allUsers) reg_purge(undo, HKEY_CURRENT_USER);  // entries of one user would win over the ones for all users
        undo.reg_drop_tree(root, kUninstallKey);

        RegList r;
        if (o.parts & kThumbs) reg_decoder(r, o.dir + L"\\uwu_wic.dll");
        reg_file_type(r, o.dir, (o.parts & kAssoc) != 0);
        if (o.parts & kMenu) reg_context_menu(r, o.dir);
        const std::wstring un = L"\"" + o.dir + L"\\uninstall.exe\"" + (o.allUsers ? L" /ALLUSERS" : L"");
        r.sz(kUninstallKey, L"DisplayName", L"UwU-Compression");
        r.sz(kUninstallKey, L"DisplayVersion", UWU_VERSION_W);
        r.sz(kUninstallKey, L"Publisher", L"UwU-Compression contributors");
        r.sz(kUninstallKey, L"DisplayIcon", L"\"" + o.dir + L"\\uwu_view.exe\",0");
        r.sz(kUninstallKey, L"InstallLocation", o.dir);
        r.sz(kUninstallKey, L"UninstallString", un);
        r.sz(kUninstallKey, L"QuietUninstallString", un + L" /S");
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t day[16];
        swprintf(day, 16, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
        r.sz(kUninstallKey, L"InstallDate", day);
        r.dw(kUninstallKey, L"EstimatedSize", DWORD(total / 1024));
        r.dw(kUninstallKey, L"NoModify", 1);
        r.dw(kUninstallKey, L"NoRepair", 1);
        r.dw(kUninstallKey, L"Parts", o.parts);
        r.dw(kUninstallKey, L"OwnFolders", need.empty() && same ? old.ownDirs : DWORD(need.size()));
        r.v.push_back({kUninstallKey, L"Files", REG_MULTI_SZ, multi_sz(names)});
        r.v.push_back({kUninstallKey, L"Shortcuts", REG_MULTI_SZ, multi_sz(links)});
        for (auto& v : prev) r.v.push_back(v);
        for (size_t i = 0; i < r.v.size(); ++i) {
            if (i == r.v.size() / 2) test_fail(L"registry");
            undo.reg_set(root, r.v[i]);
        }
        test_fail(L"end");
    } catch (const InstallError&) {
        say(50, L"Something went wrong. Putting everything back...");
        undo.roll_back();
        throw;
    } catch (const std::exception&) {
        undo.roll_back();
        throw InstallError{L"There was not enough memory."};
    }

    say(95, L"Cleaning up...");
    for (auto& p : aside) left.remove(p);
    if (old.found && !same) remove_dirs(old);
    left.schedule(o.allUsers);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    say(100, L"Done");
}

// ---- uninstall -------------------------------------------------------------------------------------------

// Removes the registry entries first (so nothing points at missing files), then shortcuts and files.
// Problems with single files do not stop it; they end up in `left`.
inline void uninstall(bool all, bool settings, const Progress& say, Leftovers& left) {
    HKEY root = root_of(all);
    if (all && !is_admin()) throw InstallError{L"Removing the program for all users needs administrator rights."};
    const Installed old = find_installed(all);
    if (!old.found) throw InstallError{L"UwU-Compression is not installed here."};
    say(10, L"Removing the file type...");
    Undo undo;
    try {
        reg_purge(undo, root);
        int n = 0;
        for (auto& s : shared_values()) {
            const std::wstring v = reg_string(root, kUninstallKey, L"Previous" + std::to_wstring(n++));
            // Give the place back only if nobody took it since, and for the file type only if that program still exists.
            if (v.empty() || !reg_string(root, s.key, s.name).empty()) continue;
            if (!*s.name && s.key == kCls + L".uwu" && !reg_key_exists(HKEY_CURRENT_USER, kCls + v) && !reg_key_exists(HKEY_LOCAL_MACHINE, kCls + v)) continue;
            RegList l;
            l.sz(s.key, s.name, v);
            undo.reg_set(root, l.v[0]);
        }
        undo.reg_drop_tree(root, kUninstallKey);
    } catch (const InstallError&) {
        undo.roll_back();
        throw;
    }
    if (settings) RegDeleteTreeW(HKEY_CURRENT_USER, (kAppKey + L"\\Converter").c_str());
    if (reg_key_empty(HKEY_CURRENT_USER, kAppKey)) RegDeleteKeyW(HKEY_CURRENT_USER, kAppKey.c_str());
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);

    say(50, L"Removing files...");
    for (auto& l : old.links) DeleteFileW(lp(l).c_str());
    std::wstring self;
    for (auto& f : old.files) {
        const std::wstring p = old.dir + L"\\" + f;
        if (!_wcsicmp(p.c_str(), module_path(nullptr).c_str())) self = p;
        else left.remove(p);
    }
    sweep(old.dir);
    left.schedule(all);
    if (!self.empty()) {
        // This program cannot delete itself while it runs: a hidden command does it a moment later. The paths go
        // through environment variables, because cmd would change special characters on its command line.
        // "rmdir" without /s only removes the folder when it is empty.
        wchar_t sys[MAX_PATH]{};
        GetSystemDirectoryW(sys, MAX_PATH);
        SetEnvironmentVariableW(L"UWU_SELF", self.c_str());
        SetEnvironmentVariableW(L"UWU_DIR", old.dir.c_str());
        std::wstring cmd = L"\"" + std::wstring(sys) + L"\\cmd.exe\" /d /v:off /c for /l %i in (1,1,120) do @if exist \"%UWU_SELF%\" (del /f /q \"%UWU_SELF%\" >nul 2>nul & if exist \"%UWU_SELF%\" ping -n 2 127.0.0.1 >nul)";
        std::wstring up;
        for (DWORD i = 0; i < old.ownDirs; ++i, up += L"\\..") cmd += L" & rmdir \"%UWU_DIR%" + up + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
    } else remove_dirs(old);
    say(100, L"Done");
}

} // namespace uwu
