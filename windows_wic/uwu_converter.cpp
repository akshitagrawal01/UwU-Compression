// UwU Converter: batch conversion to and from .uwu. The window only manages the list; every file is converted
// by a worker process (this program started with --job), which loads codec_native.dll directly.
// That gives Unicode and long paths, instant cancel, and a crash or lack of memory only fails one file.
#include "uwu_job.hpp"
#include "uwu_ui.hpp"
#include "uwu_version.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <cmath>
#include <set>
#include <thread>

using namespace uwu;

namespace {

// ---- worker process --------------------------------------------------------------------------------------

struct ModeName { const wchar_t* name; Mode mode; };
constexpr ModeName kModes[] = {{L"lossless", Mode::Lossless}, {L"lossy", Mode::Lossy}, {L"jpeg", Mode::JpegOnly}, {L"decode", Mode::Decode}};

int run_worker(int argc, wchar_t** argv) {
    Job j;
    for (int i = 2; i < argc; ++i) {
        const std::wstring k = argv[i];
        const std::wstring v = i + 1 < argc ? argv[i + 1] : L"";
        if (k == L"--mode") { for (auto& m : kModes) if (v == m.name) j.mode = m.mode; ++i; }
        else if (k == L"--format") { j.target = v == L"png" ? Target::Png : v == L"jpg" ? Target::Jpg : Target::Auto; ++i; }
        else if (k == L"--q") { j.q = _wtof(v.c_str()); ++i; }
        else if (k == L"--threads") { j.threads = _wtoi(v.c_str()); ++i; }
        else if (k == L"--no-tune") j.tune = false;
        else if (k == L"--fast") j.fast = true;
        else if (k == L"--no-verify") j.verify = false;
        else if (k == L"--no-meta") j.meta = false;
        else if (k == L"--replace") j.replace = true;
        else if (j.in.empty()) j.in = k;
        else j.out = k;
    }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    JobResult r;
    bool ok = false;
    const Api* a = api();
    if (j.in.empty() || j.out.empty()) r.error = L"Usage: --job [options] <in> <out>";
    else if (!a) r.error = L"codec_native.dll is missing or damaged, or this PC's processor is too old (AVX2 is needed).";
    else {
        try { ok = run_job(*a, j, r); }
        catch (const std::bad_alloc&) { r.error = L"Not enough memory for this image."; }
        catch (const std::exception& e) { r.error = to_wide(e.what()); }
    }
    const std::string line = ok ? "OK\t" + std::to_string(r.size) + "\t" + to_utf8(r.note) : "ERR\t0\t" + to_utf8(r.error);
    DWORD n = 0;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line.data(), DWORD(line.size()), &n, nullptr);
    return ok ? 0 : 1;
}

// ---- list of files ---------------------------------------------------------------------------------------

enum class Exists { KeepBoth, Skip, Replace };
struct Preset {
    Mode mode = Mode::Lossless;
    Target target = Target::Auto;
    int quality = 5;  // index into kQuality
    bool tune = true, fast = false, verify = true, meta = true, keepSub = true;
    Exists exists = Exists::KeepBoth;
    std::wstring outDir;  // empty: next to the original
};

struct Quality { double q; const wchar_t* name; };
constexpr Quality kQuality[] = {
    {3, L"Almost perfect"}, {4, L"Almost perfect"}, {6, L"Excellent"}, {8, L"Excellent"}, {10, L"Very good"},
    {12, L"Very good"}, {15, L"Good"}, {18, L"Good"}, {22, L"Fair"}, {27, L"Fair"}, {33, L"Low"}, {40, L"Low"}};
constexpr int kQualityCount = int(std::size(kQuality));

enum class State { Ready, Waiting, Running, Done, Skipped, Failed, Cancelled };
struct Item {
    int id = 0;
    std::wstring path, root;  // root: the folder that was added, to keep its subfolders
    uint64_t size = 0, outSize = 0;
    State state = State::Ready;
    Preset preset;
    std::wstring out, note;
    HANDLE process = nullptr;
    DWORD pid = 0;
    uint64_t memory = 0;
};

enum Id {
    ID_ADD = 100, ID_ADD_DIR, ID_REMOVE, ID_CLEAR, ID_LIST, ID_DETAIL, ID_LOSSLESS, ID_LOSSY, ID_JPEG, ID_DECODE,
    ID_QTEXT, ID_SLIDER, ID_FORMAT_TEXT, ID_FORMAT, ID_VERIFY, ID_META, ID_FAST, ID_TUNE, ID_OUT_TEXT, ID_OUT, ID_BROWSE,
    ID_EXISTS_TEXT, ID_EXISTS, ID_KEEPSUB, ID_PAR_TEXT, ID_PAR, ID_STATUS, ID_BAR, ID_OPEN, ID_STOP, ID_GO, ID_HINT, ID_ALL, ID_PASTE,
    ID_COUNT
};
constexpr UINT WM_JOB = WM_APP + 1, WM_FOUND = WM_APP + 2;
constexpr ULONG_PTR kHandoff = 0x55775501;
constexpr wchar_t kClass[] = L"UwuConverterWnd";
constexpr wchar_t kSettings[] = L"Software\\UwU-Compression\\Converter";

HWND g_wnd, g_c[ID_COUNT];
std::vector<std::unique_ptr<Item>> g_items;
std::set<std::wstring> g_known;    // lower-case paths in the list
std::set<std::wstring> g_claimed;  // output names used in this run, so two inputs never share one
int g_nextId = 1, g_running = 0, g_scanning = 0, g_sort = -1;
uint64_t g_reserved = 0;
bool g_replaceOk = false, g_sortDown = false;
std::wstring g_lastOut, g_message;
HANDLE g_jobObject;
ITaskbarList3* g_taskbar;
struct Totals { int total = 0, done = 0, failed = 0, skipped = 0; uint64_t in = 0, out = 0; } g_run;

std::wstring lower(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}

bool is_supported(const std::wstring& p) {
    const std::wstring e = ext_of(p);
    for (const wchar_t* k : {L".png", L".jpg", L".jpeg", L".jpe", L".jfif", L".bmp", L".tga", L".ppm", L".uwu"}) if (e == k) return true;
    return false;
}

std::wstring bytes_text(uint64_t b) {
    wchar_t s[32];
    if (b >= 1024 * 1024) swprintf(s, 32, L"%.2f MB", double(b) / 1048576.0);
    else if (b >= 1024) swprintf(s, 32, L"%.1f KB", double(b) / 1024.0);
    else swprintf(s, 32, L"%llu B", static_cast<unsigned long long>(b));
    return s;
}
std::wstring saved_text(uint64_t in, uint64_t out) {
    if (!in) return L"";
    const double p = (1.0 - double(out) / double(in)) * 100.0;
    wchar_t s[32];
    swprintf(s, 32, p >= 0 ? L"%.1f%%" : L"+%.1f%%", std::fabs(p));
    return s;
}

Item* find(int id) {
    for (auto& i : g_items) if (i->id == id) return i.get();
    return nullptr;
}

const wchar_t* state_text(State s) {
    switch (s) {
    case State::Waiting: return L"Waiting";
    case State::Running: return L"Converting...";
    case State::Done: return L"Done";
    case State::Skipped: return L"Skipped";
    case State::Failed: return L"Failed";
    case State::Cancelled: return L"Cancelled";
    default: return L"Ready";
    }
}

// ---- settings --------------------------------------------------------------------------------------------

DWORD get_setting(const wchar_t* name, DWORD def, DWORD top = 1) {
    DWORD v = def, n = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, kSettings, name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS ? std::min(v, top) : def;
}
void set_setting(const wchar_t* name, DWORD v) { RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, name, REG_DWORD, &v, sizeof(v)); }

int combo_index(int id) { return std::max(0, int(SendMessageW(g_c[id], CB_GETCURSEL, 0, 0))); }

Preset preset_from_ui() {
    Preset p;
    p.mode = ui::checked(g_c[ID_LOSSY]) ? Mode::Lossy : ui::checked(g_c[ID_JPEG]) ? Mode::JpegOnly
           : ui::checked(g_c[ID_DECODE]) ? Mode::Decode : Mode::Lossless;
    p.target = Target(combo_index(ID_FORMAT));
    p.quality = kQualityCount - 1 - int(SendMessageW(g_c[ID_SLIDER], TBM_GETPOS, 0, 0));
    p.tune = ui::checked(g_c[ID_TUNE]);
    p.fast = ui::checked(g_c[ID_FAST]);
    p.verify = ui::checked(g_c[ID_VERIFY]);
    p.meta = ui::checked(g_c[ID_META]);
    p.keepSub = ui::checked(g_c[ID_KEEPSUB]);
    p.exists = Exists(combo_index(ID_EXISTS));
    p.outDir = ui::text_of(g_c[ID_OUT]);
    while (!p.outDir.empty() && wcschr(L" \"", p.outDir.back())) p.outDir.pop_back();
    while (!p.outDir.empty() && wcschr(L" \"", p.outDir.front())) p.outDir.erase(0, 1);
    return p;
}

void save_settings() {
    const Preset p = preset_from_ui();
    set_setting(L"Mode", DWORD(p.mode));
    set_setting(L"Format", DWORD(p.target));
    set_setting(L"Quality", DWORD(p.quality));
    set_setting(L"Tune", p.tune);
    set_setting(L"Fast", p.fast);
    set_setting(L"Verify", p.verify);
    set_setting(L"KeepInfo", p.meta);
    set_setting(L"KeepSubfolders", p.keepSub);
    set_setting(L"IfExists", DWORD(p.exists == Exists::Replace ? Exists::KeepBoth : p.exists));  // never remember "replace"
    set_setting(L"Parallel", DWORD(combo_index(ID_PAR)));
    RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, L"OutputFolder", REG_SZ, p.outDir.c_str(), DWORD((p.outDir.size() + 1) * 2));
}

void load_settings() {
    ui::check(g_c[ID_LOSSLESS + int(get_setting(L"Mode", 0, 3))], true);
    SendMessageW(g_c[ID_FORMAT], CB_SETCURSEL, get_setting(L"Format", 0, 2), 0);
    SendMessageW(g_c[ID_SLIDER], TBM_SETPOS, TRUE, kQualityCount - 1 - LPARAM(get_setting(L"Quality", 5, DWORD(kQualityCount - 1))));
    ui::check(g_c[ID_TUNE], get_setting(L"Tune", 1));
    ui::check(g_c[ID_FAST], get_setting(L"Fast", 0));
    ui::check(g_c[ID_VERIFY], get_setting(L"Verify", 1));
    ui::check(g_c[ID_META], get_setting(L"KeepInfo", 1));
    ui::check(g_c[ID_KEEPSUB], get_setting(L"KeepSubfolders", 1));
    SendMessageW(g_c[ID_EXISTS], CB_SETCURSEL, get_setting(L"IfExists", 0), 0);
    SendMessageW(g_c[ID_PAR], CB_SETCURSEL, get_setting(L"Parallel", 0, 4), 0);
    std::vector<wchar_t> s(32768);
    DWORD n = DWORD(s.size() * 2);
    if (RegGetValueW(HKEY_CURRENT_USER, kSettings, L"OutputFolder", RRF_RT_REG_SZ, nullptr, s.data(), &n) == ERROR_SUCCESS)
        SetWindowTextW(g_c[ID_OUT], s.data());
}

// ---- running jobs ----------------------------------------------------------------------------------------

struct Probe { uint64_t pixels = 0; bool packedJpeg = false, jpeg = false; };

// Reads only the start of the file: image size for the memory estimate, and what kind of file it is.
Probe probe(const Item& it) {
    Probe p;
    HANDLE h = CreateFileW(lp(it.path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return p;
    Bytes b(512 * 1024);
    DWORD n = 0;
    ReadFile(h, b.data(), DWORD(b.size()), &n, nullptr);
    CloseHandle(h);
    p.jpeg = is_jpeg(b.data(), n);
    int w = 0, hh = 0, c = 0;
    if (is_uwu(b.data(), n)) {
        p.packedJpeg = b[4] == 3;
        p.pixels = std::min(uint64_t(le32(&b[8])) * le32(&b[12]), kMaxPixels);
    } else if (stbi_info_from_memory(b.data(), int(n), &w, &hh, &c)) p.pixels = uint64_t(w) * uint64_t(hh);
    else p.pixels = it.size * 8;
    return p;
}

// Rough guess of the peak memory of one worker (bytes per pixel); not measured for large images.
uint64_t memory_estimate(const Preset& p, const Probe& x) {
    const bool pack = x.jpeg && p.mode != Mode::Lossy;
    const uint64_t perPixel = pack ? 12 : p.mode == Mode::Lossy ? 40 : p.mode == Mode::Decode ? 20 : 60;
    return x.pixels * perPixel + 40 * 1024 * 1024;
}

int max_parallel() {
    static const int n[] = {0, 1, 2, 4, 8};
    if (const int k = n[std::min(combo_index(ID_PAR), 4)]) return k;
    // Each worker already uses several threads, so a few files at a time keep all cores busy.
    return std::clamp(int(std::thread::hardware_concurrency() + 2) / 4, 1, 8);
}

bool choose_output(Item& it, const Probe& x) {
    const Preset& p = it.preset;
    std::wstring dir = dir_of(it.path);
    if (!p.outDir.empty()) {
        dir = full_path(p.outDir);
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        const std::wstring from = dir_of(it.path);
        if (p.keepSub && !it.root.empty() && from.size() > it.root.size()) dir += from.substr(it.root.size());
        if (!make_dirs(dir + L"\\")) { it.note = L"Cannot create the output folder " + dir; return false; }
    }
    std::wstring ext = L".uwu";
    if (p.mode == Mode::Decode) ext = p.target == Target::Jpg || (p.target == Target::Auto && x.packedJpeg) ? L".jpg" : L".png";
    const std::wstring base = dir + L"\\" + stem_of(it.path);
    for (int k = 1; k < 10000; ++k) {
        const std::wstring f = k == 1 ? base + ext : base + L" (" + std::to_wstring(k) + L")" + ext;
        const bool taken = g_claimed.count(lower(f)) != 0, there = GetFileAttributesW(lp(f).c_str()) != INVALID_FILE_ATTRIBUTES;
        if (there && !taken && p.exists == Exists::Skip) {
            it.state = State::Skipped;
            it.note = name_of(f) + L" already exists";
            return false;
        }
        if (!taken && (!there || p.exists == Exists::Replace)) {
            g_claimed.insert(lower(f));
            it.out = f;
            return true;
        }
    }
    it.note = L"No free file name found.";
    return false;
}

struct Finished { int id; DWORD code; std::string text; };

bool launch(Item& it, const Probe& x) {
    std::wstring cmd = L"\"" + module_path(nullptr) + L"\" --job --threads " +
                       std::to_wstring(std::max(1u, std::thread::hardware_concurrency() / unsigned(max_parallel()))) + L" --mode ";
    for (auto& m : kModes) if (m.mode == it.preset.mode) cmd += m.name;
    if (it.preset.mode == Mode::Decode) cmd += it.preset.target == Target::Png ? L" --format png" : it.preset.target == Target::Jpg ? L" --format jpg" : L"";
    if (it.preset.mode == Mode::Lossy) cmd += L" --q " + std::to_wstring(int(kQuality[it.preset.quality].q));
    if (!it.preset.tune) cmd += L" --no-tune";
    if (it.preset.fast) cmd += L" --fast";
    if (!it.preset.verify) cmd += L" --no-verify";
    if (!it.preset.meta) cmd += L" --no-meta";
    if (it.preset.exists == Exists::Replace) cmd += L" --replace";
    cmd += L" \"" + it.path + L"\" \"" + it.out + L"\"";

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW,
                                   nullptr, nullptr, &si, &pi);
    const DWORD e = GetLastError();
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); it.note = L"Cannot start a worker: " + win_error(e); return false; }
    AssignProcessToJobObject(g_jobObject, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    it.process = pi.hProcess;
    it.pid = pi.dwProcessId;
    it.memory = memory_estimate(it.preset, x);
    it.state = State::Running;
    g_reserved += it.memory;
    ++g_running;
    std::thread([rd, id = it.id, h = pi.hProcess, wnd = g_wnd] {
        auto* f = new Finished{id, 1, {}};
        char b[1024];
        for (DWORD n = 0; ReadFile(rd, b, sizeof(b), &n, nullptr) && n;) f->text.append(b, n);
        CloseHandle(rd);
        WaitForSingleObject(h, INFINITE);
        GetExitCodeProcess(h, &f->code);
        if (!PostMessageW(wnd, WM_JOB, 0, LPARAM(f))) delete f;
    }).detach();
    return true;
}

void refresh_status();

void finish(Item& it, State s) {
    it.state = s;
    ++g_run.done;
    if (s == State::Failed) ++g_run.failed;
    if (s == State::Skipped || s == State::Cancelled) ++g_run.skipped;
    if (s == State::Done) { g_run.in += it.size; g_run.out += it.outSize; g_lastOut = it.out; }
}

// Starts waiting files while cores and memory allow it.
void pump() {
    for (auto& p : g_items) {
        Item& it = *p;
        if (g_running >= max_parallel()) break;
        if (it.state != State::Waiting) continue;
        const bool uwuFile = ext_of(it.path) == L".uwu";
        it.note.clear();
        it.outSize = 0;
        if (!is_file(it.path)) { it.note = L"The file is gone."; finish(it, State::Failed); continue; }
        if (it.preset.mode == Mode::Decode && !uwuFile) { it.note = L"Not a .uwu file"; finish(it, State::Skipped); continue; }
        if (it.preset.mode != Mode::Decode && uwuFile) { it.note = L"Already a .uwu file"; finish(it, State::Skipped); continue; }
        const Probe x = probe(it);
        if (it.preset.mode == Mode::JpegOnly && !x.jpeg) { it.note = L"Not a JPEG file"; finish(it, State::Skipped); continue; }
        // Leave a quarter of the memory that is free now. One file is always allowed to run.
        // Running workers have usually taken about half of their peak already.
        MEMORYSTATUSEX m{};
        m.dwLength = sizeof(m);
        GlobalMemoryStatusEx(&m);
        if (g_running && g_reserved + memory_estimate(it.preset, x) > (m.ullAvailPhys + g_reserved / 2) / 4 * 3) break;
        if (!choose_output(it, x)) { finish(it, it.state == State::Skipped ? State::Skipped : State::Failed); continue; }
        if (!launch(it, x)) finish(it, State::Failed);
    }
    refresh_status();
}

void on_job_done(Finished* raw) {
    std::unique_ptr<Finished> f(raw);
    Item* it = find(f->id);
    if (!it) return;
    CloseHandle(it->process);
    it->process = nullptr;
    --g_running;
    g_reserved -= it->memory;
    const size_t a = f->text.find('\t'), b = a == std::string::npos ? a : f->text.find('\t', a + 1);
    if (b != std::string::npos) it->note = to_wide(f->text.substr(b + 1));
    const bool ok = f->code == 0 && f->text.rfind("OK\t", 0) == 0;
    if (!ok) {
        // A worker that was stopped or crashed may leave its temporary file; only this worker uses this name.
        WIN32_FIND_DATAW fd{};
        const std::wstring dir = dir_of(it->out), pat = dir + L"\\~uwu" + std::to_wstring(it->pid) + L"_*.tmp";
        HANDLE h = FindFirstFileW(lp(pat).c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do DeleteFileW(lp(dir + L"\\" + fd.cFileName).c_str()); while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    if (ok) {
        it->outSize = std::strtoull(f->text.c_str() + 3, nullptr, 10);
        if (it->preset.mode != Mode::Decode && it->outSize >= it->size) it->note += L"; not smaller than the original";
        finish(*it, State::Done);
    } else if (it->state == State::Cancelled) {
        it->note.clear();
        finish(*it, State::Cancelled);
    } else {
        if (it->note.empty()) it->note = L"The worker stopped unexpectedly. The file may be damaged, or there was not enough memory.";
        finish(*it, State::Failed);
    }
    pump();
}

void queue(Item& it, const Preset& p) {
    bool idle = g_running == 0;
    for (auto& i : g_items) if (i->state == State::Waiting) idle = false;
    if (idle) { g_claimed.clear(); g_run = {}; }
    it.preset = p;
    it.state = State::Waiting;
    ++g_run.total;
}

void start_all() {
    const Preset p = preset_from_ui();
    if (p.exists == Exists::Replace && !g_replaceOk) {
        if (MessageBoxW(g_wnd, L"Existing files with the same name will be replaced, and cannot be brought back.\n\nContinue?", L"UwU Converter",
                        MB_ICONWARNING | MB_OKCANCEL | MB_DEFBUTTON2) != IDOK) return;
        g_replaceOk = true;
    }
    if (!p.outDir.empty() && PathIsRelativeW(p.outDir.c_str())) {
        MessageBoxW(g_wnd, L"Please choose a complete output folder, such as D:\\Pictures\\Converted.", L"UwU Converter", MB_ICONINFORMATION);
        return;
    }
    // New files first; when everything was handled already, the button does the whole list again.
    bool fresh = false;
    for (auto& i : g_items) if (i->state == State::Ready || i->state == State::Failed || i->state == State::Cancelled) fresh = true;
    for (auto& i : g_items) {
        if (i->state == State::Waiting || i->process) continue;
        if (!fresh || (i->state != State::Done && i->state != State::Skipped)) queue(*i, p);
    }
    save_settings();
    pump();
}

void stop_all() {
    for (auto& i : g_items) {
        if (i->state == State::Waiting) { i->note.clear(); finish(*i, State::Cancelled); }
        if (i->state == State::Running) { i->state = State::Cancelled; TerminateProcess(i->process, 9); }
    }
    refresh_status();
}

// ---- adding files ----------------------------------------------------------------------------------------

using Found = std::vector<std::pair<std::wstring, std::wstring>>;

Item* add_file(const std::wstring& path, const std::wstring& root) {
    if (!g_known.insert(lower(path)).second) {
        for (auto& i : g_items) if (lower(i->path) == lower(path)) return i.get();
        return nullptr;
    }
    auto it = std::make_unique<Item>();
    it->id = g_nextId++;
    it->path = path;
    it->root = root;
    it->size = file_size(path);
    g_items.push_back(std::move(it));
    return g_items.back().get();
}

void scan(const std::wstring& dir, const std::wstring& root, Found& out) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(lp(dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> sub;
    do {
        const std::wstring n = fd.cFileName, p = dir + L"\\" + n;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) sub.push_back(p);  // links could loop
        } else if (is_supported(p)) out.push_back({p, root});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (auto& s : sub) scan(s, root, out);
}

void add_paths(const std::vector<std::wstring>& paths) {
    int unknown = 0;
    for (std::wstring p : paths) {
        p = full_path(p);
        if (is_dir(p)) {
            while (p.back() == L'\\') p.pop_back();
            ++g_scanning;
            std::thread([p, wnd = g_wnd] {
                auto* f = new Found;
                scan(p, p, *f);
                std::sort(f->begin(), f->end(), [](auto& a, auto& b) { return StrCmpLogicalW(a.first.c_str(), b.first.c_str()) < 0; });
                if (!PostMessageW(wnd, WM_FOUND, 0, LPARAM(f))) delete f;
            }).detach();
        } else if (is_supported(p) && is_file(p)) add_file(p, L"");
        else ++unknown;
    }
    if (unknown) g_message = std::to_wstring(unknown) + L" not added: only PNG, JPG, BMP, TGA, PPM and .uwu work.";
    refresh_status();
}

// Right-click menu entries: convert at once with the saved quality settings, next to the original.
void add_verb(const std::wstring& verb, const std::vector<std::wstring>& paths) {
    if (verb == L"open") { add_paths(paths); return; }
    Preset p = preset_from_ui();
    p.outDir.clear();
    p.exists = Exists::KeepBoth;
    p.mode = verb == L"lossless" ? Mode::Lossless : verb == L"lossy" ? Mode::Lossy : Mode::Decode;
    p.target = verb == L"png" ? Target::Png : verb == L"jpg" ? Target::Jpg : Target::Auto;
    for (auto& f : paths)
        if (Item* it = add_file(full_path(f), L""); it && it->state != State::Waiting && !it->process) queue(*it, p);
    pump();
}

bool pick(HWND owner, bool folder, const wchar_t* title, std::vector<std::wstring>& out) {
    ComPtr<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) return false;
    const COMDLG_FILTERSPEC types[] = {{L"Images", L"*.png;*.jpg;*.jpeg;*.jpe;*.jfif;*.bmp;*.tga;*.ppm;*.uwu"}, {L"UwU images", L"*.uwu"}, {L"All files", L"*.*"}};
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST));
    d->SetTitle(title);
    if (!folder) d->SetFileTypes(3, types);
    if (FAILED(d->Show(owner))) return false;
    ComPtr<IShellItemArray> a;
    DWORD n = 0;
    if (FAILED(d->GetResults(a.put())) || FAILED(a->GetCount(&n))) return false;
    for (DWORD i = 0; i < n; ++i) {
        ComPtr<IShellItem> s;
        wchar_t* p = nullptr;
        if (SUCCEEDED(a->GetItemAt(i, s.put())) && SUCCEEDED(s->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            out.push_back(p);
            CoTaskMemFree(p);
        }
    }
    return !out.empty();
}

std::vector<std::wstring> dropped(HDROP h) {
    std::vector<std::wstring> v;
    for (UINT i = 0, n = DragQueryFileW(h, 0xFFFFFFFF, nullptr, 0); i < n; ++i) {
        std::wstring p(DragQueryFileW(h, i, nullptr, 0) + 1, L'\0');
        p.resize(DragQueryFileW(h, i, p.data(), UINT(p.size())));
        v.push_back(p);
    }
    return v;
}

// ---- window ----------------------------------------------------------------------------------------------

void show_detail() {
    const int k = int(SendMessageW(g_c[ID_LIST], LVM_GETNEXTITEM, WPARAM(-1), LVNI_SELECTED));
    std::wstring s;
    if (k >= 0 && k < int(g_items.size())) {
        const Item& it = *g_items[size_t(k)];
        s = it.path;
        if (it.state == State::Done && !it.out.empty()) s += L"  \u2192  " + it.out;
        s += L"\r\n" + std::wstring(state_text(it.state)) + (it.note.empty() ? L"" : L": " + it.note);
    }
    if (ui::text_of(g_c[ID_DETAIL]) != s) SetWindowTextW(g_c[ID_DETAIL], s.c_str());
}

void refresh_status() {
    HWND list = g_c[ID_LIST];
    if (int(SendMessageW(list, LVM_GETITEMCOUNT, 0, 0)) != int(g_items.size())) SendMessageW(list, LVM_SETITEMCOUNT, g_items.size(), LVSICF_NOSCROLL);
    InvalidateRect(list, nullptr, FALSE);
    bool busy = g_running > 0, ready = false;
    for (auto& i : g_items) {
        if (i->state == State::Waiting) busy = true;
        if (i->state == State::Ready) ready = true;
    }
    std::wstring s;
    if (!g_message.empty()) { s = g_message; g_message.clear(); }
    else if (g_run.total && (busy || g_run.done)) {
        s = std::to_wstring(g_run.done) + L" of " + std::to_wstring(g_run.total) + (busy ? L" files" : L" files finished");
        if (g_run.failed) s += L", " + std::to_wstring(g_run.failed) + L" failed";
        if (g_run.skipped) s += L", " + std::to_wstring(g_run.skipped) + L" skipped";
        if (g_run.in) s += L"   |   " + bytes_text(g_run.in) + L" \u2192 " + bytes_text(g_run.out);
    } else if (!g_items.empty()) s = std::to_wstring(g_items.size()) + (g_items.size() == 1 ? L" file" : L" files");
    if (g_scanning) s += L"   Looking for images...";
    SetWindowTextW(g_c[ID_STATUS], s.c_str());
    SendMessageW(g_c[ID_BAR], PBM_SETRANGE32, 0, std::max(1, g_run.total));
    SendMessageW(g_c[ID_BAR], PBM_SETPOS, WPARAM(g_run.done), 0);
    if (g_taskbar) {
        g_taskbar->SetProgressState(g_wnd, busy ? TBPF_NORMAL : TBPF_NOPROGRESS);
        if (busy) g_taskbar->SetProgressValue(g_wnd, ULONGLONG(g_run.done), ULONGLONG(std::max(1, g_run.total)));
    }
    const bool stopFocus = GetFocus() == g_c[ID_STOP];
    EnableWindow(g_c[ID_GO], !g_items.empty() && (!busy || ready));
    EnableWindow(g_c[ID_STOP], busy);
    EnableWindow(g_c[ID_CLEAR], !busy && !g_items.empty());
    if (stopFocus && !busy) SetFocus(g_c[ID_GO]);
    EnableWindow(g_c[ID_OPEN], !g_lastOut.empty());
    ShowWindow(g_c[ID_HINT], g_items.empty() ? SW_SHOWNA : SW_HIDE);
    show_detail();
}

void update_options() {
    const Preset p = preset_from_ui();
    const bool lossy = p.mode == Mode::Lossy, dec = p.mode == Mode::Decode, full = lossy || p.mode == Mode::Lossless;
    for (int id : {ID_SLIDER, ID_QTEXT}) ShowWindow(g_c[id], dec ? SW_HIDE : SW_SHOWNA);
    for (int id : {ID_FORMAT, ID_FORMAT_TEXT}) ShowWindow(g_c[id], dec ? SW_SHOWNA : SW_HIDE);
    EnableWindow(g_c[ID_SLIDER], lossy);
    EnableWindow(g_c[ID_TUNE], lossy);
    EnableWindow(g_c[ID_FAST], full);
    EnableWindow(g_c[ID_META], full);
    EnableWindow(g_c[ID_VERIFY], !dec);
    EnableWindow(g_c[ID_KEEPSUB], !p.outDir.empty());
    wchar_t s[80] = L"Quality: exact copy";
    if (lossy) swprintf(s, 80, L"Quality: %ls (Q %g%ls)", kQuality[p.quality].name, kQuality[p.quality].q, p.quality == 5 ? L", default" : L"");
    SetWindowTextW(g_c[ID_QTEXT], s);
}

void layout() {
    using ui::S;
    RECT rc{};
    GetClientRect(g_wnd, &rc);
    const int W = rc.right, H = rc.bottom, M = S(16), g = S(8), bh = S(30), row = S(25);
    HDWP d = BeginDeferWindowPos(40);
    auto put = [&](int id, int x, int y, int w, int h) { d = DeferWindowPos(d, g_c[id], nullptr, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE); };
    int x = M;
    for (auto [id, w] : {std::pair<int, int>{ID_ADD, 110}, {ID_ADD_DIR, 110}, {ID_REMOVE, 90}, {ID_CLEAR, 90}}) { put(id, x, S(12), S(w), bh); x += S(w) + g; }

    const int foot = H - S(46);
    const int save = foot - S(12) - 2 * S(32);
    const int opts = save - S(8) - 4 * row;
    const int det = opts - S(10) - S(38);
    const int listTop = S(50);
    put(ID_LIST, M, listTop, W - 2 * M, det - S(6) - listTop);
    put(ID_HINT, M + S(20), listTop + std::max(S(40), (det - listTop) / 2 - S(24)), W - 2 * M - S(40), S(48));
    put(ID_DETAIL, M, det, W - 2 * M, S(36));

    const int mid = M + S(452), rw = W - M - mid;
    for (int i = 0; i < 4; ++i) put(ID_LOSSLESS + i, M, opts + i * row, S(440), row);
    put(ID_QTEXT, mid, opts + S(4), S(204), row - S(4));
    put(ID_SLIDER, mid + S(204), opts, std::max(S(100), rw - S(204)), row);
    put(ID_FORMAT_TEXT, mid, opts + S(4), S(60), row - S(4));
    put(ID_FORMAT, mid + S(62), opts, std::min(rw - S(62), S(290)), S(200));
    put(ID_VERIFY, mid, opts + row, rw, row);
    put(ID_META, mid, opts + 2 * row, rw, row);
    put(ID_FAST, mid, opts + 3 * row, S(200), row);
    put(ID_TUNE, mid + S(204), opts + 3 * row, rw - S(204), row);

    const int lab = S(100), r2 = save + S(32);
    put(ID_OUT_TEXT, M, save + S(4), lab, row - S(4));
    put(ID_BROWSE, W - M - S(90), save - S(1), S(90), S(26));
    put(ID_OUT, M + lab, save, W - 2 * M - lab - S(98), S(24));
    put(ID_EXISTS_TEXT, M, r2 + S(4), lab, row - S(4));
    put(ID_EXISTS, M + lab, r2, S(190), S(200));
    put(ID_KEEPSUB, M + lab + S(204), r2, S(130), row);
    put(ID_PAR_TEXT, mid, r2 + S(4), S(98), row - S(4));
    put(ID_PAR, mid + S(100), r2, S(110), S(200));

    put(ID_GO, W - M - S(120), foot, S(120), S(32));
    put(ID_STOP, W - M - S(204) - g, foot, S(84), S(32));
    put(ID_OPEN, W - M - S(328) - 2 * g, foot, S(124), S(32));
    const int sw = W - 2 * M - S(328) - 4 * g;
    put(ID_STATUS, M, foot, sw, S(18));
    put(ID_BAR, M, foot + S(22), sw, S(6));
    EndDeferWindowPos(d);

    HWND list = g_c[ID_LIST];
    RECT lr{};
    GetClientRect(list, &lr);
    static const int w[] = {0, 180, 78, 78, 66, 230};
    int rest = lr.right;
    for (int i = 1; i < 6; ++i) { SendMessageW(list, LVM_SETCOLUMNWIDTH, WPARAM(i), S(w[i])); rest -= S(w[i]); }
    SendMessageW(list, LVM_SETCOLUMNWIDTH, 0, std::max(S(140), rest));
}

void create_controls() {
    auto add = [&](int id, const wchar_t* cls, const wchar_t* text, DWORD style, DWORD ex = 0) { g_c[id] = ui::add(g_wnd, cls, text, style, id, ex); };
    const DWORD push = WS_TABSTOP | BS_PUSHBUTTON, chk = WS_TABSTOP | BS_AUTOCHECKBOX, combo = WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL;
    add(ID_ADD, WC_BUTTONW, L"&Add files...", push | WS_GROUP);
    add(ID_ADD_DIR, WC_BUTTONW, L"Add &folder...", push);
    add(ID_REMOVE, WC_BUTTONW, L"&Remove", push);
    add(ID_CLEAR, WC_BUTTONW, L"&Clear list", push);
    add(ID_HINT, WC_STATICW, L"Drop images or folders here\r\nPNG, JPG, BMP, TGA, PPM and .uwu", SS_CENTER);
    add(ID_LIST, WC_LISTVIEWW, L"Files", WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | WS_BORDER | WS_CLIPSIBLINGS);
    add(ID_DETAIL, WC_EDITW, L"", ES_MULTILINE | ES_READONLY);
    add(ID_LOSSLESS, WC_BUTTONW, L"&Lossless: every pixel is kept (JPEG files are packed byte for byte)", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON);
    add(ID_LOSSY, WC_BUTTONW, L"&Smaller files: lossy, with a quality setting", BS_AUTORADIOBUTTON);
    add(ID_JPEG, WC_BUTTONW, L"&JPEG files only: pack byte for byte, skip everything else", BS_AUTORADIOBUTTON);
    add(ID_DECODE, WC_BUTTONW, L"&Back to normal images: .uwu to PNG or JPG", BS_AUTORADIOBUTTON);
    add(ID_QTEXT, WC_STATICW, L"Quality", WS_GROUP);
    add(ID_SLIDER, TRACKBAR_CLASSW, L"Quality", WS_TABSTOP | TBS_NOTICKS | TBS_HORZ);
    add(ID_FORMAT_TEXT, WC_STATICW, L"Sa&ve as:", 0);
    add(ID_FORMAT, WC_COMBOBOXW, L"", combo);
    add(ID_VERIFY, WC_BUTTONW, L"C&heck every file after converting", chk);
    add(ID_META, WC_BUTTONW, L"&Keep photo information and colour profile", chk);
    add(ID_FAST, WC_BUTTONW, L"Faster, slightly lar&ger files", chk);
    add(ID_TUNE, WC_BUTTONW, L"&Tune for the eye", chk);
    add(ID_OUT_TEXT, WC_STATICW, L"Save i&n:", 0);
    add(ID_OUT, WC_EDITW, L"", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL);
    add(ID_BROWSE, WC_BUTTONW, L"Bro&wse...", push);
    add(ID_EXISTS_TEXT, WC_STATICW, L"If a file &exists:", 0);
    add(ID_EXISTS, WC_COMBOBOXW, L"", combo);
    add(ID_KEEPSUB, WC_BUTTONW, L"Keep s&ubfolders", chk);
    add(ID_PAR_TEXT, WC_STATICW, L"Files at &once:", 0);
    add(ID_PAR, WC_COMBOBOXW, L"", combo);
    add(ID_STATUS, WC_STATICW, L"", SS_LEFT | SS_ENDELLIPSIS | SS_NOPREFIX);
    add(ID_BAR, PROGRESS_CLASSW, L"", 0);
    add(ID_OPEN, WC_BUTTONW, L"Show &in folder", push);
    add(ID_STOP, WC_BUTTONW, L"Cancel", push);
    add(ID_GO, WC_BUTTONW, L"Convert", WS_TABSTOP | BS_DEFPUSHBUTTON);

    for (auto s : {L"Automatic: original JPEG, or PNG", L"PNG", L"JPG"}) SendMessageW(g_c[ID_FORMAT], CB_ADDSTRING, 0, LPARAM(s));
    for (auto s : {L"Keep both (add a number)", L"Skip", L"Replace it"}) SendMessageW(g_c[ID_EXISTS], CB_ADDSTRING, 0, LPARAM(s));
    for (auto s : {L"Automatic", L"1", L"2", L"4", L"8"}) SendMessageW(g_c[ID_PAR], CB_ADDSTRING, 0, LPARAM(s));
    SendMessageW(g_c[ID_SLIDER], TBM_SETRANGE, FALSE, MAKELPARAM(0, kQualityCount - 1));
    SendMessageW(g_c[ID_SLIDER], TBM_SETPAGESIZE, 0, 2);
    Edit_SetCueBannerText(g_c[ID_OUT], L"Next to the original file");
    SendMessageW(g_c[ID_OUT], EM_SETLIMITTEXT, 32000, 0);
    HWND list = g_c[ID_LIST];
    SendMessageW(list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_INFOTIP | LVS_EX_LABELTIP);
    static const wchar_t* const head[] = {L"Name", L"Folder", L"Size", L"New size", L"Saved", L"Status"};
    for (int i = 0; i < 6; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_FMT | LVCF_WIDTH;
        c.fmt = i >= 2 && i <= 4 ? LVCFMT_RIGHT : LVCFMT_LEFT;
        c.cx = 60;
        c.pszText = const_cast<wchar_t*>(head[i]);
        SendMessageW(list, LVM_INSERTCOLUMNW, WPARAM(i), LPARAM(&c));
    }
}

void remove_selected() {
    for (int i = int(g_items.size()) - 1; i >= 0; --i) {
        if (!(SendMessageW(g_c[ID_LIST], LVM_GETITEMSTATE, WPARAM(i), LVIS_SELECTED) & LVIS_SELECTED)) continue;
        Item& it = *g_items[size_t(i)];
        if (it.process) continue;
        if (it.state == State::Waiting) --g_run.total;
        g_known.erase(lower(it.path));
        g_items.erase(g_items.begin() + i);
    }
    ListView_SetItemState(g_c[ID_LIST], -1, 0, LVIS_SELECTED);
    refresh_status();
}

void sort_by(int col) {
    g_sortDown = g_sort == col && !g_sortDown;
    g_sort = col;
    std::stable_sort(g_items.begin(), g_items.end(), [&](const auto& pa, const auto& pb) {
        const Item &a = g_sortDown ? *pb : *pa, &b = g_sortDown ? *pa : *pb;
        auto ratio = [](const Item& i) { return i.outSize && i.size ? double(i.outSize) / double(i.size) : 9e9; };
        switch (col) {
        case 0: return StrCmpLogicalW(name_of(a.path).c_str(), name_of(b.path).c_str()) < 0;
        case 1: return StrCmpLogicalW(a.path.c_str(), b.path.c_str()) < 0;
        case 2: return a.size < b.size;
        case 3: return a.outSize < b.outSize;
        case 4: return ratio(a) < ratio(b);
        default: return a.state > b.state;
        }
    });
    refresh_status();
}

LRESULT on_list(NMHDR* h) {
    if (h->code == LVN_GETDISPINFOW) {
        auto& li = reinterpret_cast<NMLVDISPINFOW*>(h)->item;
        if (!(li.mask & LVIF_TEXT) || li.iItem < 0 || li.iItem >= int(g_items.size())) return 0;
        const Item& it = *g_items[size_t(li.iItem)];
        static std::wstring s;
        const bool done = it.state == State::Done;
        switch (li.iSubItem) {
        case 0: s = name_of(it.path); break;
        case 1: s = dir_of(it.path); break;
        case 2: s = bytes_text(it.size); break;
        case 3: s = done ? bytes_text(it.outSize) : L""; break;
        case 4: s = done && it.preset.mode != Mode::Decode ? saved_text(it.size, it.outSize) : L""; break;
        default: s = std::wstring(state_text(it.state)) + (it.note.empty() ? L"" : (done ? L", " : L": ") + it.note); break;
        }
        lstrcpynW(li.pszText, s.c_str(), li.cchTextMax);
    } else if (h->code == NM_CUSTOMDRAW) {
        auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(h);
        if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
        if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
            const size_t k = cd->nmcd.dwItemSpec;
            cd->clrText = ui::t.text;
            if (cd->iSubItem == 5 && k < g_items.size()) {
                const State s = g_items[k]->state;
                cd->clrText = s == State::Failed ? ui::t.bad : s == State::Done ? ui::t.good : ui::t.dim;
            } else if (cd->iSubItem == 1) cd->clrText = ui::t.dim;
        }
    } else if (h->code == LVN_ITEMCHANGED || h->code == LVN_ODSTATECHANGED) {
        show_detail();
    } else if (h->code == LVN_COLUMNCLICK) {
        sort_by(reinterpret_cast<NMLISTVIEW*>(h)->iSubItem);
    } else if (h->code == LVN_KEYDOWN) {
        if (reinterpret_cast<NMLVKEYDOWN*>(h)->wVKey == VK_DELETE) remove_selected();
    } else if (h->code == NM_DBLCLK) {
        const int k = reinterpret_cast<NMITEMACTIVATE*>(h)->iItem;
        if (k >= 0 && k < int(g_items.size())) {
            const Item& it = *g_items[size_t(k)];
            const std::wstring f = it.state == State::Done ? it.out : it.path;
            if (it.state == State::Failed) MessageBoxW(g_wnd, (it.path + L"\n\n" + it.note).c_str(), L"UwU Converter", MB_ICONERROR);
            else ShellExecuteW(g_wnd, nullptr, f.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }
    return 0;
}

void show_in_folder(const std::wstring& f) {
    if (PIDLIST_ABSOLUTE p = ILCreateFromPathW(f.c_str())) {
        SHOpenFolderAndSelectItems(p, 0, nullptr, 0);
        ILFree(p);
    }
}

void on_command(int id, int code) {
    std::vector<std::wstring> v;
    switch (id) {
    case ID_ADD: if (pick(g_wnd, false, L"Add images", v)) add_paths(v); break;
    case ID_ADD_DIR: if (pick(g_wnd, true, L"Add a folder and its subfolders", v)) add_paths(v); break;
    case ID_BROWSE: if (pick(g_wnd, true, L"Save converted files in", v)) SetWindowTextW(g_c[ID_OUT], v[0].c_str()); break;
    case ID_REMOVE: remove_selected(); break;
    case ID_CLEAR:
        g_items.clear();
        g_known.clear();
        g_run = {};
        refresh_status();
        break;
    case ID_GO: start_all(); break;
    case ID_STOP: case IDCANCEL: stop_all(); break;
    case ID_OPEN: show_in_folder(g_lastOut); break;
    case ID_ALL:
        if (GetFocus() == g_c[ID_OUT]) SendMessageW(g_c[ID_OUT], EM_SETSEL, 0, -1);
        else { ListView_SetItemState(g_c[ID_LIST], -1, LVIS_SELECTED, LVIS_SELECTED); }
        break;
    case ID_PASTE:
        if (GetFocus() == g_c[ID_OUT]) SendMessageW(g_c[ID_OUT], WM_PASTE, 0, 0);
        else if (OpenClipboard(g_wnd)) {
            if (HANDLE h = GetClipboardData(CF_HDROP)) v = dropped(static_cast<HDROP>(h));
            CloseClipboard();
            if (!v.empty()) add_paths(v);
        }
        break;
    case ID_OUT: if (code == EN_CHANGE) update_options(); break;
    case ID_LOSSLESS: case ID_LOSSY: case ID_JPEG: case ID_DECODE: update_options(); break;
    }
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE:
        g_wnd = h;
        ui::load_theme();
        ui::theme_window(h);
        ui::set_dpi(h);
        create_controls();
        load_settings();
        update_options();
        refresh_status();
        DragAcceptFiles(h, TRUE);
        return 0;
    case WM_SIZE:
        if (w != SIZE_MINIMIZED) layout();
        return 0;
    case WM_GETMINMAXINFO: {
        RECT r{0, 0, ui::S(880), ui::S(540)};
        AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, ui::dpi);
        reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
        return 0;
    }
    case WM_DPICHANGED: {
        const RECT* r = reinterpret_cast<RECT*>(l);
        ui::set_dpi(h, LOWORD(w));
        for (int i = ID_ADD; i <= ID_HINT; ++i) SendMessageW(g_c[i], WM_SETFONT, WPARAM(ui::font), TRUE);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (l && !wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet")) ui::refresh_theme(h);
        return 0;
    case WM_ERASEBKGND: {
        RECT r{};
        GetClientRect(h, &r);
        FillRect(reinterpret_cast<HDC>(w), &r, ui::t.bgBrush);
        return 1;
    }
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(l) == g_c[ID_HINT]) {
            SetTextColor(reinterpret_cast<HDC>(w), ui::t.dim);
            SetBkColor(reinterpret_cast<HDC>(w), ui::t.field);
            return LRESULT(ui::t.fieldBrush);
        }
        return ui::ctl_color(m, w);
    case WM_CTLCOLOREDIT: case WM_CTLCOLORBTN: case WM_CTLCOLORLISTBOX:
        return ui::ctl_color(m, w);
    case WM_NOTIFY: {
        auto* n = reinterpret_cast<NMHDR*>(l);
        if (n->hwndFrom == g_c[ID_LIST]) return on_list(n);
        if (n->code == NM_CUSTOMDRAW && n->hwndFrom != g_c[ID_SLIDER]) return ui::draw_button(reinterpret_cast<NMCUSTOMDRAW*>(l), g_c[ID_GO]);
        return 0;
    }
    case WM_HSCROLL: update_options(); return 0;
    case WM_COMMAND: on_command(LOWORD(w), HIWORD(w)); return 0;
    case WM_DROPFILES: {
        const auto v = dropped(reinterpret_cast<HDROP>(w));
        DragFinish(reinterpret_cast<HDROP>(w));
        add_paths(v);
        return 0;
    }
    case WM_COPYDATA: {  // another copy of this program hands over its files
        auto* c = reinterpret_cast<COPYDATASTRUCT*>(l);
        if (c->dwData != kHandoff || c->cbData < 2 || c->cbData % 2) return FALSE;
        const std::wstring all(static_cast<const wchar_t*>(c->lpData), c->cbData / 2);
        std::vector<std::wstring> v;
        for (size_t i = 0, k; i < all.size() && (k = all.find(L'\0', i)) != std::wstring::npos; i = k + 1) v.push_back(all.substr(i, k - i));
        if (v.empty()) return FALSE;
        const std::wstring verb = v[0];
        v.erase(v.begin());
        if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
        SetForegroundWindow(h);
        add_verb(verb, v);
        return TRUE;
    }
    case WM_JOB: on_job_done(reinterpret_cast<Finished*>(l)); return 0;
    case WM_FOUND: {
        std::unique_ptr<Found> f(reinterpret_cast<Found*>(l));
        --g_scanning;
        for (auto& [p, r] : *f) add_file(p, r);
        refresh_status();
        return 0;
    }
    case WM_CLOSE:
        if (g_running && MessageBoxW(h, L"Files are still being converted. Stop and close?", L"UwU Converter", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) return 0;
        save_settings();
        stop_all();
        for (int i = 0; g_running && i < 200; ++i) {  // let stopped workers remove their temporary files
            MSG msg{};
            while (PeekMessageW(&msg, h, WM_JOB, WM_JOB, PM_REMOVE)) DispatchMessageW(&msg);
            Sleep(10);
        }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Gives the files to a converter window that is already open. Explorer starts one process per selected file,
// so this is what turns a multi-selection into one list.
bool hand_over(const std::wstring& verb, const std::vector<std::wstring>& paths) {
    for (int i = 0; i < 100; ++i, Sleep(100)) {  // the first process may still be creating its window
        HWND w = FindWindowW(kClass, nullptr);
        if (!w) continue;
        std::wstring all = verb + L'\0';
        for (auto& p : paths) all += full_path(p) + L'\0';
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        AllowSetForegroundWindow(pid);
        COPYDATASTRUCT c{kHandoff, DWORD(all.size() * 2), all.data()};
        DWORD_PTR ok = 0;
        return SendMessageTimeoutW(w, WM_COPYDATA, 0, LPARAM(&c), SMTO_ABORTIFHUNG, 15000, &ok) && ok;
    }
    return false;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2 && !wcscmp(argv[1], L"--job")) return run_worker(argc, argv);
#ifdef UWU_TEST_HOOKS
    HKEY test = nullptr;  // tests must not touch the user's settings
    RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\UwUSetupTest\\HKCU", 0, nullptr, 0, KEY_ALL_ACCESS, nullptr, &test, nullptr);
    ui::load_theme();
    const DWORD light = !ui::t.dark;
    RegSetKeyValueW(test, ui::kThemeKey, L"AppsUseLightTheme", REG_DWORD, &light, sizeof(light));
    RegOverridePredefKey(HKEY_CURRENT_USER, test);
#endif

    std::wstring verb = L"open";
    std::vector<std::wstring> paths;
    for (int i = 1; i < argc; ++i) {
        if (!wcscmp(argv[i], L"--verb") && i + 1 < argc) verb = argv[++i];
        else paths.push_back(argv[i]);
    }
    HANDLE one = CreateMutexW(nullptr, FALSE, L"Local\\UwUConverterInstance");
    if (one && GetLastError() == ERROR_ALREADY_EXISTS && hand_over(verb, paths)) return 0;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    g_jobObject = CreateJobObjectW(nullptr, nullptr);  // closing this program also ends its workers
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_jobObject, JobObjectExtendedLimitInformation, &lim, sizeof(lim));
    CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_taskbar));

    if (!ui::main_window(kClass, L"UwU Converter", wnd_proc, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 940, 640)) return 1;
    if (!paths.empty()) add_verb(verb, paths);
    ShowWindow(g_wnd, show);
    SetFocus(g_c[ID_ADD]);

    ACCEL acc[] = {{FCONTROL | FVIRTKEY, 'O', ID_ADD}, {FCONTROL | FVIRTKEY, 'V', ID_PASTE}, {FCONTROL | FVIRTKEY, 'A', ID_ALL}};
    HACCEL ha = CreateAcceleratorTableW(acc, 3);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (TranslateAcceleratorW(g_wnd, ha, &msg) || IsDialogMessageW(g_wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CloseHandle(g_jobObject);
    return 0;
}
