// UwU Viewer: shows .uwu images (and what Windows itself can read) with zoom, pan, fullscreen and "Save as".
// Files are read and decoded on background threads; the window stays responsive. The next and previous images
// of the folder are prepared in advance, so that changing to them takes no time.
#include "uwu_export.hpp"
#include "uwu_ui.hpp"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

using namespace uwu;

namespace {

constexpr wchar_t kTitle[] = L"UwU Viewer";
constexpr UINT WM_LOADED = WM_APP + 1, WM_FRAME = WM_APP + 2, WM_SAVED = WM_APP + 3, WM_FILES = WM_APP + 4;
enum Id { ID_OPEN = 1, ID_PREV, ID_NEXT, ID_OUTZ, ID_INZ, ID_FIT, ID_ACTUAL, ID_SAVE, ID_INFO, ID_FULL, ID_BUTTONS_END, ID_FIRST, ID_LAST, ID_FOLDER, ID_CLOSE };

// The image at half, quarter, ... size with premultiplied alpha, so that zooming out is fast and smooth.
struct Level { int w = 0, h = 0; std::shared_ptr<uint8_t> px; };
struct Image {  // without pic.px it is only the preview stored in the file: pic has the real size, small[0] the pixels
    Picture pic;
    std::vector<Level> small;
};

struct Stamp {  // tells whether a file changed since it was read
    uint64_t size = 0, time = 0;
    bool operator==(const Stamp&) const = default;
};
struct Entry {  // a file that was read, whether it worked or not
    std::wstring path, error;
    Stamp stamp;
    std::shared_ptr<const Image> img;
    std::shared_ptr<const Bytes> anim;  // the file itself, for animations
    uint64_t memory() const {
        if (!img) return 0;
        uint64_t n = uint64_t(img->pic.stride()) * img->pic.h + img->pic.jpeg.size() + (anim ? anim->size() : 0);
        for (auto& l : img->small) n += uint64_t(l.w) * l.h * 4;
        return n;
    }
};
using EntryPtr = std::shared_ptr<const Entry>;
struct Loaded { unsigned gen = 0; EntryPtr entry; };
struct Files { unsigned scan = 0; std::vector<std::wstring> list; };
struct Saved { std::wstring note, error; };

HWND g_wnd, g_btn[ID_BUTTONS_END], g_tip;
HFONT g_icons;
std::shared_ptr<const Image> g_img;
std::wstring g_path, g_error;
uint64_t g_bytes = 0;
std::vector<std::wstring> g_files;
int g_dir = 1;             // the direction the user is browsing in
unsigned g_shownGen = 0;   // the request that g_img answers
bool g_fit = true, g_drag = false, g_info = false, g_full = false, g_loading = false, g_slow = false, g_saving = false;
double g_zoom = 1, g_cx = 0, g_cy = 0;  // g_cx, g_cy: image point shown in the middle of the window
POINT g_dragAt{};
WINDOWPLACEMENT g_place{};

// ---- loading ---------------------------------------------------------------------------------------------

std::mutex g_lock;  // for everything up to the atomics
std::condition_variable g_wake;
std::wstring g_want, g_scan;             // the file to show and the file whose folder is to be listed; empty: none
std::deque<std::wstring> g_ahead;        // files to prepare when nothing else is going on
std::vector<std::wstring> g_keep;        // files whose images stay in memory, most important first
std::vector<EntryPtr> g_cache;
std::vector<std::wstring> g_busy;        // files being decoded
int g_showing = 0;                       // threads working on a file the user asked for
bool g_preparing = false;                // a thread is working on g_ahead
std::atomic<unsigned> g_gen{0}, g_scanGen{0};
std::atomic<bool> g_framePending{false};

template <int CH, bool Straight>
void halve(const uint8_t* src, int w, int h, const Level& l, int from, int to) {
    const size_t stride = size_t(w) * CH;
    for (int y = from; y < to; ++y) {
        const uint8_t* a = src + size_t(y) * 2 * stride;
        const uint8_t* b = y * 2 + 1 < h ? a + stride : a;
        uint8_t* d = l.px.get() + size_t(y) * l.w * 4;
        for (int x = 0; x < l.w; ++x, a += 2 * CH, b += 2 * CH, d += 4) {
            const int r = x * 2 + 1 < w ? CH : 0;
            if constexpr (Straight) {
                uint32_t s[4] = {2, 2, 2, 2};
                for (const uint8_t* k : {a, a + r, b, b + r}) {
                    for (int c = 0; c < 3; ++c) s[c] += (k[c] * k[3] + 127u) / 255;
                    s[3] += k[3];
                }
                for (int c = 0; c < 4; ++c) d[c] = uint8_t(s[c] / 4);
            } else {
                for (int c = 0; c < CH; ++c) d[c] = uint8_t((a[c] + a[r + c] + b[c] + b[r + c] + 2u) / 4);
                if constexpr (CH == 3) d[3] = 255;
            }
        }
    }
}

void build_levels(Image& im) {
    im.small.clear();
    const Picture& p = im.pic;
    int w = p.w, h = p.h, ch = p.ch;
    const uint8_t* src = p.px.get();
    while (std::max(w, h) > 512) {
        Level l;
        l.w = (w + 1) / 2;
        l.h = (h + 1) / 2;
        l.px = alloc_px(uint64_t(l.w) * l.h * 4);
        if (!l.px) return;
        const auto fn = ch == 3 ? halve<3, false> : im.small.empty() ? halve<4, true> : halve<4, false>;
        in_bands(l.h, uint64_t(w) * h, [&](int from, int to) { fn(src, w, h, l, from, to); });
        im.small.push_back(l);
        src = l.px.get();
        w = l.w;
        h = l.h;
        ch = 4;
    }
}

// Screens are close to sRGB, so convert images that carry another profile (phone photos are often Display P3).
void to_srgb(Picture& p) {
    if (!icc_is_rgb(p.meta.icc)) return;
    const UINT stride = UINT(p.stride());
    if (uint64_t(stride) * p.h > 0xFFFFFFFFu) return;
    auto out = alloc_px(uint64_t(stride) * p.h);
    if (!out) return;
    std::atomic<bool> ok{true};
    in_bands(p.h, uint64_t(p.w) * p.h, [&](int from, int to) {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            ComPtr<IWICImagingFactory> fac;
            ComPtr<IWICBitmap> bmp;
            ComPtr<IWICColorContext> src, dst;
            ComPtr<IWICColorTransform> tr;
            WICPixelFormatGUID pf = p.ch == 4 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
            const UINT rows = UINT(to - from), size = stride * rows;
            uint8_t* const at = p.px.get() + size_t(from) * stride;
            if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(fac.put()))) ||
                FAILED(fac->CreateBitmapFromMemory(UINT(p.w), rows, pf, stride, size, at, bmp.put())) ||
                FAILED(fac->CreateColorContext(src.put())) || FAILED(src->InitializeFromMemory(p.meta.icc.data(), UINT(p.meta.icc.size()))) ||
                FAILED(fac->CreateColorContext(dst.put())) || FAILED(dst->InitializeFromExifColorSpace(1)) ||
                FAILED(fac->CreateColorTransformer(tr.put())) || FAILED(tr->Initialize(bmp.get(), src.get(), dst.get(), pf)) ||
                FAILED(tr->CopyPixels(nullptr, stride, size, out.get() + size_t(from) * stride))) ok = false;
        }
        if (SUCCEEDED(co)) CoUninitialize();
    });
    if (ok) p.px = std::move(out);
}

bool viewable(const std::wstring& name, bool uwuOnly) {
    const std::wstring e = ext_of(name);
    if (uwuOnly || e == L".uwu") return e == L".uwu";
    for (const wchar_t* k : {L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".tif", L".tiff", L".webp"}) if (e == k) return true;
    return false;
}

std::vector<std::wstring> scan_folder(const std::wstring& path) {
    std::vector<std::wstring> v;
    const std::wstring dir = dir_of(path);
    const bool uwuOnly = ext_of(path) == L".uwu";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileExW(lp(dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return v;
    do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && viewable(fd.cFileName, uwuOnly)) v.push_back(dir + L"\\" + fd.cFileName);
    while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return StrCmpLogicalW(a.c_str(), b.c_str()) < 0; });
    return v;
}

// Shows the frames of an animation one after the other until another image is opened.
void play(const Api& a, const Bytes& blob, unsigned gen, const Picture& first) {
    while (g_gen == gen) {
        void* h = nullptr;
        uwu_image info{};
        info.struct_size = sizeof(info);
        const uint32_t flags = UWU_DECODE_8BIT | UWU_DECODE_BGR | (first.alpha ? UWU_DECODE_RGBA : UWU_DECODE_RGB);
        if (a.anim_open(blob.data(), blob.size(), kMaxPixels, flags, &h, &info) != 0) return;
        for (int rc = 0; g_gen == gen && rc == 0;) {
            const ULONGLONG t0 = GetTickCount64();
            uwu_image f{};
            f.struct_size = sizeof(f);
            rc = a.anim_next(h, &f);
            if (rc < 0) { a.anim_close(h); return; }
            if (rc > 0) break;
            auto im = std::make_unique<Image>();
            im->pic = first;
            im->pic.px = std::shared_ptr<uint8_t>(f.pixels, a.free);
            im->pic.w = f.width;
            im->pic.h = f.height;
            im->pic.ch = f.channels;
            if (im->pic.ch < 3) break;
            build_levels(*im);
            while (g_framePending && g_gen == gen) Sleep(5);
            if (g_gen != gen) break;
            g_framePending = true;
            if (!PostMessageW(g_wnd, WM_FRAME, gen, LPARAM(im.get()))) break;
            im.release();
            const ULONGLONG until = t0 + ULONGLONG(f.duration_ms > 0 ? f.duration_ms : 100);
            while (g_gen == gen && GetTickCount64() < until) Sleep(DWORD(std::min<ULONGLONG>(15, until - GetTickCount64() + 1)));
        }
        a.anim_close(h);
    }
}

Stamp stamp_of(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(lp(path).c_str(), GetFileExInfoStandard, &d)) return {};
    return {uint64_t(d.nFileSizeHigh) << 32 | d.nFileSizeLow, uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32 | d.ftLastWriteTime.dwLowDateTime};
}

bool same_path(const std::wstring& a, const std::wstring& b) { return !_wcsicmp(a.c_str(), b.c_str()); }

// Decodes a file completely.
EntryPtr decode_file(const std::wstring& path, const Stamp& stamp, const std::shared_ptr<const Bytes>& blob) {
    auto r = std::make_shared<Entry>();
    r->path = path;
    r->stamp = stamp;
    const Api* a = api();
    auto im = std::make_shared<Image>();
    HRESULT hr = S_OK;
    if (is_uwu(blob->data(), blob->size()) || ext_of(path) == L".uwu") {
        if (!a) r->error = L"codec_native.dll is missing or damaged, or this PC's processor is too old (AVX2 is needed).";
        else hr = decode(*a, blob->data(), blob->size(), {}, im->pic, &r->error);
    } else if (FAILED(hr = wic_decode(blob->data(), blob->size(), nullptr, im->pic))) r->error = L"Windows cannot read this image.";
    else {
        im->pic.fullW = im->pic.w;
        im->pic.fullH = im->pic.h;
    }
    if (r->error.empty() && SUCCEEDED(hr)) {
        if (im->pic.frames > 1) r->anim = blob;
        to_srgb(im->pic);
        make_upright(im->pic);
        build_levels(*im);
        r->img = std::move(im);
    }
    return r;
}

// The small preview that large files contain, to have something to show while the image itself is decoded.
EntryPtr preview_of(const std::wstring& path, const Stamp& stamp, const Bytes& blob) {
    const Api* a = api();
    Picture p;
    uwu_image i{};
    auto im = std::make_shared<Image>();
    if (!a || !decode_preview(*a, blob.data(), blob.size(), p) || p.alpha || FAILED(describe(*a, blob.data(), blob.size(), im->pic, i))) return nullptr;
    p.meta.icc = im->pic.meta.icc;
    to_srgb(p);
    if (!make_upright(p)) return nullptr;
    Level l;
    l.w = p.w;
    l.h = p.h;
    l.px = alloc_px(uint64_t(p.w) * p.h * 4);
    if (!l.px) return nullptr;
    for (size_t k = 0, n = size_t(p.w) * p.h; k < n; ++k) {
        std::memcpy(l.px.get() + k * 4, p.px.get() + k * 3, 3);
        l.px.get()[k * 4 + 3] = 255;
    }
    im->small.push_back(l);
    im->pic.w = p.fullW;
    im->pic.h = p.fullH;
    auto r = std::make_shared<Entry>();
    r->path = path;
    r->stamp = stamp;
    r->img = std::move(im);
    return r;
}

uint64_t cache_limit() {  // images in memory may take a third of what is free, at most 1.5 GB
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) ? std::min<uint64_t>(m.ullAvailPhys / 3, 1536ULL << 20) : 256ULL << 20;
}
uint64_t cache_size() {
    uint64_t n = 0;
    for (auto& e : g_cache) n += e->memory();
    return n;
}

EntryPtr cached(const std::wstring& path, const Stamp& stamp) {
    for (auto& e : g_cache) if (e->stamp == stamp && same_path(e->path, path)) return e;
    return nullptr;
}

// Drops images that are no longer near the shown one, and the least important ones when they take too much memory.
void trim_cache() {
    auto rank = [](const EntryPtr& e) {
        size_t k = 0;
        while (k < g_keep.size() && !same_path(g_keep[k], e->path)) ++k;
        return k;
    };
    std::erase_if(g_cache, [&](auto& e) { return rank(e) == g_keep.size(); });
    std::sort(g_cache.begin(), g_cache.end(), [&](auto& a, auto& b) { return rank(a) < rank(b); });
    const uint64_t limit = cache_limit() + cache_size() / 3;  // what is cached already is not free any more
    while (!g_cache.empty() && cache_size() > limit) g_cache.pop_back();
}

// Decodes a file, or waits for the thread that is doing it. Null when the user moved on before it started.
EntryPtr fetch(const std::wstring& path, const Stamp& stamp, const std::shared_ptr<const Bytes>& blob, unsigned gen) {
    {
        std::unique_lock<std::mutex> l(g_lock);
        for (;;) {
            if (g_gen != gen) return nullptr;
            if (auto e = cached(path, stamp)) return e;
            const bool same = std::any_of(g_busy.begin(), g_busy.end(), [&](auto& b) { return same_path(b, path); });
            if (!same && g_busy.size() < 2) break;  // one that is no longer needed may still be finishing
            g_wake.wait(l);
        }
        g_busy.push_back(path);
    }
    EntryPtr r;
    try { r = decode_file(path, stamp, blob); }
    catch (...) {}
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_busy.erase(std::find(g_busy.begin(), g_busy.end(), path));
        if (r && r->img) {
            std::erase_if(g_cache, [&](auto& e) { return same_path(e->path, path); });
            g_cache.push_back(r);
            trim_cache();
        }
    }
    g_wake.notify_all();
    if (r) return r;
    auto bad = std::make_shared<Entry>();
    bad->path = path;
    bad->error = L"Not enough memory for this image.";
    return bad;
}

std::shared_ptr<const Bytes> read_shared(const std::wstring& path, std::wstring& error) {
    auto b = std::make_shared<Bytes>();
    return read_file(path, *b, error) ? b : nullptr;
}

void post(const EntryPtr& e, unsigned gen) {
    auto r = std::make_unique<Loaded>(Loaded{gen, e});
    if (e && g_gen == gen && PostMessageW(g_wnd, WM_LOADED, 0, LPARAM(r.get()))) r.release();
}

EntryPtr show(const std::wstring& path, unsigned gen) {
    const Stamp stamp = stamp_of(path);
    EntryPtr e;
    {
        std::lock_guard<std::mutex> l(g_lock);
        e = cached(path, stamp);
    }
    if (!e) {
        std::wstring error;
        const auto blob = read_shared(path, error);
        if (blob) {
            if (g_gen == gen) post(preview_of(path, stamp, *blob), gen);
            e = fetch(path, stamp, blob, gen);
        } else {
            auto bad = std::make_shared<Entry>();
            bad->path = path;
            bad->error = error;
            e = bad;
        }
    }
    post(e, gen);
    return e;
}

void prepare(const std::wstring& path, unsigned gen) {
    const Stamp stamp = stamp_of(path);
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (cached(path, stamp) || cache_size() > cache_limit()) return;
    }
    std::wstring error;
    if (const auto blob = read_shared(path, error)) fetch(path, stamp, blob, gen);
}

// Several of these run, so that a new request never waits for an old one to finish.
void worker() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);  // the codec's own threads stay normal
    std::unique_lock<std::mutex> l(g_lock);
    for (;;) {
        g_wake.wait(l, [] { return !g_want.empty() || !g_scan.empty() || (!g_ahead.empty() && !g_preparing && g_busy.empty() && !g_showing); });
        const unsigned gen = g_gen;
        if (!g_want.empty()) {
            const std::wstring path = std::exchange(g_want, {});
            ++g_showing;
            l.unlock();
            EntryPtr e;
            try { e = show(path, gen); }
            catch (...) {
                auto bad = std::make_shared<Entry>();
                bad->path = path;
                bad->error = L"Not enough memory for this image.";
                post(bad, gen);
            }
            l.lock();
            --g_showing;
            g_wake.notify_all();
            if (e && e->anim && e->img) {
                l.unlock();
                try { play(*api(), *e->anim, gen, e->img->pic); } catch (...) {}
                l.lock();
            }
        } else if (!g_scan.empty()) {
            const std::wstring path = std::exchange(g_scan, {});
            const unsigned scan = g_scanGen;
            l.unlock();
            try {
                auto f = std::make_unique<Files>(Files{scan, scan_folder(path)});
                if (PostMessageW(g_wnd, WM_FILES, 0, LPARAM(f.get()))) f.release();
            } catch (...) {}
            l.lock();
        } else {
            g_preparing = true;
            l.unlock();
            Sleep(40);  // the shown image is drawn first
            l.lock();
            if (g_gen == gen && !g_showing && !g_ahead.empty()) {
                const std::wstring path = std::exchange(g_ahead.front(), {});
                g_ahead.pop_front();
                l.unlock();
                try { prepare(path, gen); } catch (...) {}
                l.lock();
            }
            g_preparing = false;
            g_wake.notify_all();
        }
    }
}

// Decides which images to have ready: the shown one, the next, the previous, and the one after the next.
void plan_ahead() {
    std::vector<std::wstring> keep{g_path};
    const int n = int(g_files.size());
    for (int i = 0; i < n; ++i) {
        if (!same_path(g_files[size_t(i)], g_path)) continue;
        for (int step : {g_dir, -g_dir, 2 * g_dir}) {
            const std::wstring& f = g_files[size_t(((i + step) % n + n) % n)];
            if (std::none_of(keep.begin(), keep.end(), [&](auto& k) { return same_path(k, f); })) keep.push_back(f);
        }
        break;
    }
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_ahead.assign(keep.begin() + 1, keep.end());
        g_keep = std::move(keep);
        trim_cache();
    }
    g_wake.notify_all();
}

void open_file(const std::wstring& path, bool scan) {
    g_path = full_path(path);
    g_loading = true;
    {
        std::lock_guard<std::mutex> l(g_lock);
        g_want = g_path;  // a request that was not started yet is simply replaced
        if (scan) { g_scan = g_path; ++g_scanGen; }
        ++g_gen;
    }
    plan_ahead();  // also wakes the workers
    SetTimer(g_wnd, 1, 250, nullptr);  // "Loading" only appears when it takes a moment
}

// ---- drawing ---------------------------------------------------------------------------------------------

int bar_height() { return g_full ? 0 : ui::S(46); }

RECT view_rect() {
    RECT r{};
    GetClientRect(g_wnd, &r);
    r.bottom = std::max(r.top, r.bottom - bar_height());
    return r;
}

double fit_zoom() {
    const RECT r = view_rect();
    return std::min({1.0, double(r.right) / g_img->pic.w, double(r.bottom) / g_img->pic.h});
}
double zoom_now() { return !g_img ? 1 : g_fit ? fit_zoom() : g_zoom; }

// Keeps the image in view: centred while it is smaller than the window, otherwise without empty borders.
void clamp_pan() {
    if (!g_img) return;
    const RECT r = view_rect();
    const double z = zoom_now(), hw = r.right / z / 2, hh = r.bottom / z / 2, W = g_img->pic.w, H = g_img->pic.h;
    g_cx = g_fit || hw * 2 >= W ? W / 2 : std::clamp(g_cx, hw, W - hw);
    g_cy = g_fit || hh * 2 >= H ? H / 2 : std::clamp(g_cy, hh, H - hh);
}

// Draws the visible part into `out` (32 bits per pixel, W x H). Transparent areas show a checkerboard.
void render(uint32_t* out, int W, int H) {
    const Image& im = *g_img;
    const double z = zoom_now(), x0 = W / 2.0 - g_cx * z, y0 = H / 2.0 - g_cy * z;
    const double ox = std::round(x0), oy = std::round(y0);  // whole pixels keep 100% perfectly sharp
    const bool preview = !im.pic.px;
    int lev = preview;
    for (double k = z; !preview && k <= 0.5 && lev < int(im.small.size()); k *= 2) ++lev;
    const uint8_t* src = lev ? im.small[size_t(lev) - 1].px.get() : im.pic.px.get();
    const int sw = lev ? im.small[size_t(lev) - 1].w : im.pic.w, sh = lev ? im.small[size_t(lev) - 1].h : im.pic.h, ch = lev ? 4 : im.pic.ch;
    const double fx = double(sw) / (im.pic.w * z), fy = double(sh) / (im.pic.h * z);
    const bool nearest = (z >= 3 && !preview) || (lev == 0 && z == 1), straight = lev == 0 && ch == 4;
    const int left = std::max(0, int(ox)), right = std::min(W, int(std::ceil(ox + im.pic.w * z)));
    const int top = std::max(0, int(oy)), bottom = std::min(H, int(std::ceil(oy + im.pic.h * z)));
    const COLORREF bg = ui::t.dark || g_full ? RGB(24, 24, 24) : RGB(238, 238, 238);
    const uint32_t back = uint32_t(GetRValue(bg)) << 16 | uint32_t(GetGValue(bg)) << 8 | GetBValue(bg);
    const int cell = ui::S(8), dark = ui::t.dark ? 52 : 205, lightC = ui::t.dark ? 78 : 255;

    auto rows = [&](int from, int to) {
        for (int y = from; y < to; ++y) {
            uint32_t* d = out + size_t(y) * W;
            std::fill(d, d + W, back);
            if (y < top || y >= bottom) continue;
            const double v = (y + 0.5 - oy) * fy - (nearest ? 0 : 0.5);
            const int yi = std::clamp(int(std::floor(v)), 0, sh - 1), yj = nearest ? yi : std::min(yi + 1, sh - 1);
            const uint32_t wy = nearest || v < 0 ? 0 : uint32_t((v - yi) * 256) & 255;
            const uint8_t *ra = src + size_t(yi) * sw * ch, *rb = src + size_t(yj) * sw * ch;
            for (int x = left; x < right; ++x) {
                const double u = (x + 0.5 - ox) * fx - (nearest ? 0 : 0.5);
                const int xi = std::clamp(int(std::floor(u)), 0, sw - 1), xj = nearest ? xi : std::min(xi + 1, sw - 1);
                const uint32_t wx = nearest || u < 0 ? 0 : uint32_t((u - xi) * 256) & 255;
                const uint8_t* q[4] = {ra + size_t(xi) * ch, ra + size_t(xj) * ch, rb + size_t(xi) * ch, rb + size_t(xj) * ch};
                const uint32_t w[4] = {(256 - wx) * (256 - wy), wx * (256 - wy), (256 - wx) * wy, wx * wy};
                uint32_t s[4] = {0, 0, 0, 0};
                for (int k = 0; k < 4; ++k) {
                    if (!w[k]) continue;
                    const uint32_t al = ch == 4 ? q[k][3] : 255;
                    for (int c = 0; c < 3; ++c) s[c] += w[k] * (straight ? (q[k][c] * al + 127) / 255 : q[k][c]);
                    s[3] += w[k] * al;
                }
                uint32_t c[4];
                for (int k = 0; k < 4; ++k) c[k] = (s[k] + 32768) >> 16;
                if (c[3] < 255) {
                    const uint32_t under = uint32_t(((x / cell + y / cell) & 1) ? dark : lightC) * (255 - c[3]) / 255;
                    for (int k = 0; k < 3; ++k) c[k] = std::min(255u, c[k] + under);
                }
                d[x] = c[2] << 16 | c[1] << 8 | c[0];
            }
        }
    };
    const int n = std::clamp(int(std::thread::hardware_concurrency()) / 2, 1, 6);
    std::vector<std::thread> th;
    for (int i = 1; i < n; ++i) {
        th.emplace_back([&rows, H, n, i] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            rows(H * i / n, H * (i + 1) / n);
        });
    }
    rows(0, H / n);
    for (auto& t : th) t.join();
}

std::wstring size_text(uint64_t b) {
    wchar_t s[40];
    if (b >= 1048576) swprintf(s, 40, L"%.2f MB", double(b) / 1048576.0);
    else swprintf(s, 40, L"%.1f KB", double(b) / 1024.0);
    return s;
}

std::wstring info_text() {
    const Picture& p = g_img->pic;
    const wchar_t* kind = p.payload == UWU_PAYLOAD_V6 ? L"UwU, lossy" : p.payload == UWU_PAYLOAD_LL || p.payload == UWU_PAYLOAD_HBD ? L"UwU, lossless"
                        : p.payload == UWU_PAYLOAD_JPEG ? L"UwU, packed JPEG (exact original inside)" : nullptr;
    const double raw = double(p.w) * p.h * (p.alpha || p.ch == 4 ? 4 : 3) * (p.bits > 8 ? 2 : 1);
    wchar_t s[200];
    std::wstring t = name_of(g_path) + L"\n";
    swprintf(s, 200, L"%d \u00d7 %d pixels (%.1f megapixels)\n", p.w, p.h, double(p.w) * p.h / 1e6);
    t += s;
    t += std::wstring(L"Type: ") + (kind ? kind : (ext_of(g_path) + L" image").c_str() + 1) + L"\n";
    swprintf(s, 200, L"File: %ls, %.2f bits per pixel, %.1f\u00d7 smaller than raw\n", size_text(g_bytes).c_str(),
             double(g_bytes) * 8 / (double(p.w) * p.h) / std::max(1, p.frames), raw * std::max(1, p.frames) / double(std::max<uint64_t>(1, g_bytes)));
    t += s;
    t += L"Colour: " + std::to_wstring(p.bits) + L" bits per channel" + (p.ch == 4 ? L", with transparency" : L"") + (p.meta.icc.empty() ? L"" : L", colour profile") +
         (p.meta.cicp.empty() ? L"" : L", HDR or wide colour") + L"\n";
    if (p.frames > 1) t += L"Animation: " + std::to_wstring(p.frames) + L" frames\n";
    if (!p.meta.exif.empty() || !p.meta.xmp.empty()) t += L"Photo information: yes\n";
    t += dir_of(g_path);
    return t;
}

void paint(HDC wdc) {
    RECT rc{};
    GetClientRect(g_wnd, &rc);
    const RECT v = view_rect();
    if (rc.right <= 0 || rc.bottom <= 0) return;
    static HBITMAP bmp = nullptr;
    static uint32_t* bits = nullptr;
    static SIZE have{};
    if (!bmp || have.cx != rc.right || have.cy != rc.bottom) {
        if (bmp) DeleteObject(bmp);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), rc.right, -rc.bottom, 1, 32, BI_RGB, 0, 0, 0, 0, 0};
        void* p = nullptr;
        bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
        bits = static_cast<uint32_t*>(p);
        have = {rc.right, rc.bottom};
        if (!bmp) return;
    }
    GdiFlush();
    HDC dc = CreateCompatibleDC(wdc);
    HGDIOBJ old = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);
    RECT area = v;
    if (g_img) {
        clamp_pan();
        if (v.bottom > 0) render(bits, v.right, v.bottom);
    } else {
        FillRect(dc, &area, ui::t.bgBrush);
    }
    const std::wstring msg = !g_error.empty() ? name_of(g_path) + L"\n" + g_error : !g_img && !g_loading ? L"Drop an image here, or press Ctrl+O to open one" : L"";
    if (!msg.empty()) {
        FillRect(dc, &area, ui::t.bgBrush);
        SelectObject(dc, ui::font);
        SetTextColor(dc, g_error.empty() ? ui::t.dim : ui::t.bad);
        RECT m{ui::S(20), 0, v.right - ui::S(20), v.bottom};
        RECT need = m;
        DrawTextW(dc, msg.c_str(), -1, &need, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
        m.top = std::max(0L, (v.bottom - (need.bottom - need.top)) / 2);
        DrawTextW(dc, msg.c_str(), -1, &m, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    }
    auto box = [&](const std::wstring& s, int x, int y) {
        SelectObject(dc, ui::font);
        RECT r{0, 0, std::max<LONG>(ui::S(100), v.right - ui::S(60)), 0};
        DrawTextW(dc, s.c_str(), -1, &r, DT_CALCRECT | DT_NOPREFIX | DT_WORDBREAK);
        OffsetRect(&r, x + ui::S(12), y + ui::S(8));
        RECT b = r;
        InflateRect(&b, ui::S(12), ui::S(8));
        FillRect(dc, &b, ui::t.fieldBrush);
        FrameRect(dc, &b, ui::t.lineBrush);
        SetTextColor(dc, ui::t.text);
        DrawTextW(dc, s.c_str(), -1, &r, DT_NOPREFIX | DT_WORDBREAK);
    };
    if (g_info && g_img && g_error.empty()) box(info_text(), ui::S(12), ui::S(12));
    if (g_saving) box(L"Saving...", ui::S(12), v.bottom - ui::S(48));
    else if (g_slow) box(L"Loading...", ui::S(12), v.bottom - ui::S(48));
    if (!g_full) {
        RECT bar{0, v.bottom, rc.right, rc.bottom};
        FillRect(dc, &bar, ui::t.bgBrush);
        RECT ln{0, v.bottom, rc.right, v.bottom + 1};
        FillRect(dc, &ln, ui::t.lineBrush);
        SelectObject(dc, ui::font);
        SetTextColor(dc, ui::t.dim);
        RECT l = bar;
        l.left += ui::S(14);
        l.right = l.left + ui::S(150);
        for (size_t i = 0; i < g_files.size(); ++i)
            if (!_wcsicmp(g_files[i].c_str(), g_path.c_str()))
                DrawTextW(dc, (std::to_wstring(i + 1) + L" of " + std::to_wstring(g_files.size())).c_str(), -1, &l, DT_SINGLELINE | DT_VCENTER);
        if (g_img) {
            RECT r = bar;
            r.right -= ui::S(14);
            DrawTextW(dc, (std::to_wstring(int(std::lround(zoom_now() * 100))) + L"%").c_str(), -1, &r, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        }
    }
    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, old);
    DeleteDC(dc);
}

// ---- commands --------------------------------------------------------------------------------------------

void redraw() { InvalidateRect(g_wnd, nullptr, FALSE); }

void update_ui() {
    const bool many = g_files.size() > 1, ok = g_img && g_error.empty();
    EnableWindow(g_btn[ID_PREV], many);
    EnableWindow(g_btn[ID_NEXT], many);
    for (int i : {ID_OUTZ, ID_INZ, ID_FIT, ID_ACTUAL, ID_INFO}) EnableWindow(g_btn[i], ok);
    EnableWindow(g_btn[ID_SAVE], ok && !g_saving && g_img->pic.payload != UWU_PAYLOAD_UNKNOWN);
    std::wstring t = kTitle;
    if (!g_path.empty()) t = name_of(g_path) + (ok ? L" (" + std::to_wstring(g_img->pic.w) + L" \u00d7 " + std::to_wstring(g_img->pic.h) + L")" : L"") + L" - " + kTitle;
    SetWindowTextW(g_wnd, t.c_str());
    redraw();
}

void set_zoom(double z, POINT at) {  // the image point under `at` stays where it is
    if (!g_img) return;
    clamp_pan();
    const RECT r = view_rect();
    const double old = zoom_now(), dx = at.x - r.right / 2.0, dy = at.y - r.bottom / 2.0;
    z = std::clamp(z, std::min(0.02, fit_zoom()), 32.0);
    if (std::fabs(z - 1) < 0.04) z = 1;
    g_cx += dx / old - dx / z;
    g_cy += dy / old - dy / z;
    g_zoom = z;
    g_fit = false;
    redraw();
}
void zoom_step(double f) {
    const RECT r = view_rect();
    set_zoom(zoom_now() * f, {r.right / 2, r.bottom / 2});
}

void go(int step, int absolute = -1) {
    if (g_files.empty()) return;
    const int n = int(g_files.size());
    int k = 0;
    for (int i = 0; i < n; ++i) if (!_wcsicmp(g_files[size_t(i)].c_str(), g_path.c_str())) k = i;
    g_dir = absolute == 0 || (absolute < 0 && step > 0) ? 1 : -1;
    k = absolute >= 0 ? std::min(absolute, n - 1) : (k + step + n) % n;
    open_file(g_files[size_t(k)], false);
}

void full_screen(bool on) {
    if (on == g_full) return;
    const LONG_PTR style = GetWindowLongPtrW(g_wnd, GWL_STYLE);
    g_full = on;
    for (int i = ID_OPEN; i < ID_BUTTONS_END; ++i) ShowWindow(g_btn[i], on ? SW_HIDE : SW_SHOWNA);
    if (on) {
        g_place.length = sizeof(g_place);
        GetWindowPlacement(g_wnd, &g_place);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(g_wnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_wnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(g_wnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_wnd, &g_place);
        SetWindowPos(g_wnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
    redraw();
}

void open_dialog() {
    ComPtr<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) return;
    const COMDLG_FILTERSPEC f[] = {{L"Images", L"*.uwu;*.png;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.webp"}, {L"UwU images", L"*.uwu"}, {L"All files", L"*.*"}};
    d->SetFileTypes(3, f);
    ComPtr<IShellItem> s;
    wchar_t* p = nullptr;
    if (SUCCEEDED(d->Show(g_wnd)) && SUCCEEDED(d->GetResult(s.put())) && SUCCEEDED(s->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
        open_file(p, true);
        CoTaskMemFree(p);
    }
}

void save_dialog() {
    if (!g_img || g_img->pic.payload == UWU_PAYLOAD_UNKNOWN) return;
    const bool packed = g_img->pic.payload == UWU_PAYLOAD_JPEG;
    ComPtr<IFileSaveDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(d.put())))) return;
    const COMDLG_FILTERSPEC f[] = {{L"PNG (exact pixels)", L"*.png"}, {packed ? L"JPG (the exact original file)" : L"JPG (smaller, not exact)", L"*.jpg"}};
    d->SetFileTypes(2, f);
    d->SetFileTypeIndex(packed ? 2 : 1);
    d->SetDefaultExtension(packed ? L"jpg" : L"png");
    d->SetFileName(stem_of(g_path).c_str());
    d->SetTitle(L"Save as PNG or JPG");
    ComPtr<IShellItem> s;
    wchar_t* p = nullptr;
    if (FAILED(d->Show(g_wnd)) || FAILED(d->GetResult(s.put())) || FAILED(s->GetDisplayName(SIGDN_FILESYSPATH, &p))) return;
    std::wstring out = p;
    CoTaskMemFree(p);
    const std::wstring e = ext_of(out);
    const Target want = e == L".jpg" || e == L".jpeg" ? Target::Jpg : Target::Png;
    if (want == Target::Png && e != L".png") out += L".png";
    g_saving = true;
    update_ui();
    std::thread([in = g_path, out, want] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto* r = new Saved;
        try {
            Bytes blob, data;
            bool jpg = false;
            if (read_file(in, blob, r->error) && SUCCEEDED(export_image(*api(), blob, want, data, jpg, r->note, r->error)))
                write_file_safe(out, data.data(), data.size(), true, r->error);  // the dialog already asked about replacing
        } catch (...) { r->error = L"Not enough memory."; }
        CoUninitialize();
        PostMessageW(g_wnd, WM_SAVED, 0, LPARAM(r));
    }).detach();
}

void command(int id) {
    const RECT r = view_rect();
    switch (id) {
    case ID_OPEN: open_dialog(); break;
    case ID_PREV: go(-1); break;
    case ID_NEXT: go(1); break;
    case ID_FIRST: go(0, 0); break;
    case ID_LAST: go(0, INT_MAX); break;
    case ID_INZ: zoom_step(1.25); break;
    case ID_OUTZ: zoom_step(1 / 1.25); break;
    case ID_FIT: g_fit = true; redraw(); break;
    case ID_ACTUAL: set_zoom(1, {r.right / 2, r.bottom / 2}); break;
    case ID_SAVE: if (!g_saving) save_dialog(); break;
    case ID_INFO: g_info = !g_info; redraw(); break;
    case ID_FULL: full_screen(!g_full); break;
    case ID_FOLDER:
        if (PIDLIST_ABSOLUTE p = ILCreateFromPathW(g_path.c_str())) { SHOpenFolderAndSelectItems(p, 0, nullptr, 0); ILFree(p); }
        break;
    case ID_CLOSE: if (g_full) full_screen(false); else PostMessageW(g_wnd, WM_CLOSE, 0, 0); break;
    }
    SetFocus(g_wnd);  // keyboard shortcuts belong to the window, not to the button just clicked
}

void context_menu(POINT at) {
    HMENU m = CreatePopupMenu();
    const UINT ok = g_img && g_error.empty() ? MF_STRING : MF_STRING | MF_GRAYED, many = g_files.size() > 1 ? MF_STRING : MF_STRING | MF_GRAYED;
    AppendMenuW(m, MF_STRING, ID_OPEN, L"&Open...\tCtrl+O");
    AppendMenuW(m, IsWindowEnabled(g_btn[ID_SAVE]) ? MF_STRING : MF_STRING | MF_GRAYED, ID_SAVE, L"&Save as PNG or JPG...\tCtrl+S");
    AppendMenuW(m, ok, ID_FOLDER, L"Show in &folder");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, many, ID_PREV, L"&Previous\tLeft");
    AppendMenuW(m, many, ID_NEXT, L"&Next\tRight");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, ok, ID_INZ, L"Zoom &in\t+");
    AppendMenuW(m, ok, ID_OUTZ, L"Zoom o&ut\t-");
    AppendMenuW(m, ok | (g_fit ? MF_CHECKED : 0), ID_FIT, L"Fit to &window\t0");
    AppendMenuW(m, ok, ID_ACTUAL, L"&Actual size\t1");
    AppendMenuW(m, g_full ? MF_CHECKED : 0, ID_FULL, L"F&ull screen\tF11");
    AppendMenuW(m, ok | (g_info ? MF_CHECKED : 0), ID_INFO, L"Image in&formation\tI");
    const int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, g_wnd, nullptr);
    DestroyMenu(m);
    if (id) command(id);
}

struct Button { int id; const wchar_t* icon; const wchar_t* name; const wchar_t* tip; };
constexpr Button kButtons[] = {
    {ID_OPEN, L"\uE8E5", L"Open", L"Open (Ctrl+O)"}, {ID_PREV, L"\uE76B", L"Previous", L"Previous image (Left)"},
    {ID_NEXT, L"\uE76C", L"Next", L"Next image (Right)"}, {ID_OUTZ, L"\uE71F", L"Zoom out", L"Zoom out (-)"},
    {ID_INZ, L"\uE8A3", L"Zoom in", L"Zoom in (+)"}, {ID_FIT, L"\uE9A6", L"Fit to window", L"Fit to window (0)"},
    {ID_ACTUAL, nullptr, L"Actual size", L"Actual size (1)"}, {ID_SAVE, L"\uE792", L"Save as", L"Save as PNG or JPG (Ctrl+S)"},
    {ID_INFO, L"\uE946", L"Information", L"Image information (I)"}, {ID_FULL, L"\uE740", L"Full screen", L"Full screen (F11)"}};

void layout() {
    RECT rc{};
    GetClientRect(g_wnd, &rc);
    const int s = ui::S(36), gap = ui::S(4), total = int(std::size(kButtons)) * (s + gap) - gap;
    int x = (rc.right - total) / 2;
    for (auto& b : kButtons) { SetWindowPos(g_btn[b.id], nullptr, x, rc.bottom - ui::S(41), s, s, SWP_NOZORDER | SWP_NOACTIVATE); x += s + gap; }
    redraw();
}

void make_icon_font() {
    if (g_icons) DeleteObject(g_icons);
    // Windows 11 has the first font, Windows 10 the second; both use the same codes.
    auto mk = [](const wchar_t* face) { return CreateFontW(-ui::S(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face); };
    g_icons = mk(L"Segoe Fluent Icons");
    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, g_icons);
    wchar_t face[64]{};
    GetTextFaceW(dc, 64, face);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    if (_wcsicmp(face, L"Segoe Fluent Icons")) { DeleteObject(g_icons); g_icons = mk(L"Segoe MDL2 Assets"); }
}

LRESULT draw_tool(NMCUSTOMDRAW* cd) {
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND h = cd->hdr.hwndFrom;
    const int id = GetDlgCtrlID(h);
    const bool on = (id == ID_INFO && g_info) || (id == ID_FIT && g_fit && g_img);
    FillRect(cd->hdc, &cd->rc, (cd->uItemState & CDIS_HOT) || on ? ui::t.lineBrush : ui::t.bgBrush);
    SetBkMode(cd->hdc, TRANSPARENT);
    SetTextColor(cd->hdc, IsWindowEnabled(h) ? ui::t.text : ui::t.dark ? RGB(90, 90, 90) : RGB(180, 180, 180));
    for (auto& b : kButtons) {
        if (b.id != id) continue;
        HGDIOBJ old = SelectObject(cd->hdc, b.icon ? g_icons : ui::fontBold);
        DrawTextW(cd->hdc, b.icon ? b.icon : L"1:1", -1, &cd->rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(cd->hdc, old);
    }
    return CDRF_SKIPDEFAULT;
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = h;
        ui::load_theme();
        ui::theme_window(h);
        ui::set_dpi(h);
        make_icon_font();
        g_tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, h, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (ui::t.dark) ui::set_theme(g_tip, L"DarkMode_Explorer");
        for (auto& b : kButtons) {
            g_btn[b.id] = ui::add(h, WC_BUTTONW, b.name, BS_PUSHBUTTON, b.id);
            TOOLINFOW ti{};
            ti.cbSize = sizeof(ti);
            ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
            ti.hwnd = h;
            ti.uId = UINT_PTR(g_btn[b.id]);
            ti.lpszText = const_cast<wchar_t*>(b.tip);
            SendMessageW(g_tip, TTM_ADDTOOLW, 0, LPARAM(&ti));
        }
        DragAcceptFiles(h, TRUE);
        update_ui();
        return 0;
    }
    case WM_SIZE: if (w != SIZE_MINIMIZED) layout(); return 0;
    case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {ui::S(640), ui::S(360)}; return 0;
    case WM_DPICHANGED: {
        const RECT* r = reinterpret_cast<RECT*>(l);
        ui::set_dpi(h, LOWORD(w));
        make_icon_font();
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (l && !wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet")) ui::refresh_theme(h);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        paint(BeginPaint(h, &ps));
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_TIMER: KillTimer(h, 1); g_slow = g_loading; redraw(); return 0;
    case WM_NOTIFY:
        if (reinterpret_cast<NMHDR*>(l)->code == NM_CUSTOMDRAW) return draw_tool(reinterpret_cast<NMCUSTOMDRAW*>(l));
        return 0;
    case WM_COMMAND: command(LOWORD(w)); return 0;
    case WM_LOADED: {
        const std::unique_ptr<Loaded> r(reinterpret_cast<Loaded*>(l));
        if (r->gen != g_gen) return 0;  // the user already moved on
        const Entry& e = *r->entry;
        const bool preview = e.img && !e.img->pic.px;
        if (!preview) {
            KillTimer(h, 1);
            g_loading = g_slow = false;
        }
        // The complete image replaces its preview without a jump.
        const bool stay = g_shownGen == r->gen && g_img && e.img && g_img->pic.w == e.img->pic.w && g_img->pic.h == e.img->pic.h;
        g_shownGen = r->gen;
        g_path = e.path;
        g_error = e.error;
        g_bytes = e.stamp.size;
        g_img = e.img;
        if (!stay) g_fit = true;
        update_ui();
        return 0;
    }
    case WM_FILES: {
        const std::unique_ptr<Files> r(reinterpret_cast<Files*>(l));
        if (r->scan != g_scanGen) return 0;
        g_files = std::move(r->list);
        plan_ahead();
        update_ui();
        return 0;
    }
    case WM_FRAME: {
        std::unique_ptr<Image> im(reinterpret_cast<Image*>(l));
        g_framePending = false;
        if (unsigned(w) == g_gen && g_img) { g_img = std::move(im); redraw(); }
        return 0;
    }
    case WM_SAVED: {
        std::unique_ptr<Saved> r(reinterpret_cast<Saved*>(l));
        g_saving = false;
        update_ui();
        if (!r->error.empty()) MessageBoxW(h, (L"The image was not saved.\n\n" + r->error).c_str(), kTitle, MB_ICONERROR);
        else if (!r->note.empty()) MessageBoxW(h, (L"Saved.\n\n" + r->note + L".").c_str(), kTitle, MB_ICONINFORMATION);
        return 0;
    }
    case WM_MOUSEWHEEL: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        ScreenToClient(h, &p);
        set_zoom(zoom_now() * std::pow(1.2, GET_WHEEL_DELTA_WPARAM(w) / 120.0), p);
        return 0;
    }
    case WM_LBUTTONDOWN:
        SetFocus(h);
        if (g_img && GET_Y_LPARAM(l) < view_rect().bottom) {
            g_drag = true;
            g_dragAt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            SetCapture(h);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (g_drag && g_img && !g_fit) {
            const double z = zoom_now();
            g_cx -= (GET_X_LPARAM(l) - g_dragAt.x) / z;
            g_cy -= (GET_Y_LPARAM(l) - g_dragAt.y) / z;
            g_dragAt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            redraw();
        }
        return 0;
    case WM_LBUTTONUP: if (g_drag) ReleaseCapture(); return 0;
    case WM_CAPTURECHANGED: g_drag = false; return 0;
    case WM_LBUTTONDBLCLK: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (!g_img || p.y >= view_rect().bottom) return 0;
        if (g_fit && zoom_now() < 1) set_zoom(1, p); else command(ID_FIT);
        return 0;
    }
    case WM_CONTEXTMENU: {
        POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (p.x == -1 && p.y == -1) { p = {ui::S(40), ui::S(40)}; ClientToScreen(h, &p); }
        context_menu(p);
        return 0;
    }
    case WM_KEYDOWN: {
        const bool ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
        const double step = ui::S(80) / zoom_now();
        if (ctrl && w == 'O') command(ID_OPEN);
        else if (ctrl && w == 'S') { if (IsWindowEnabled(g_btn[ID_SAVE])) command(ID_SAVE); }
        else if (shift && (w == VK_LEFT || w == VK_RIGHT)) { g_cx += w == VK_LEFT ? -step : step; redraw(); }
        else if (w == VK_UP || w == VK_DOWN) { g_cy += w == VK_UP ? -step : step; redraw(); }
        else if (w == VK_LEFT || w == VK_PRIOR || w == VK_BACK) command(ID_PREV);
        else if (w == VK_RIGHT || w == VK_NEXT || w == VK_SPACE) command(ID_NEXT);
        else if (w == VK_HOME) command(ID_FIRST);
        else if (w == VK_END) command(ID_LAST);
        else if (w == VK_OEM_PLUS || w == VK_ADD) command(ID_INZ);
        else if (w == VK_OEM_MINUS || w == VK_SUBTRACT) command(ID_OUTZ);
        else if (w == '0' || w == VK_NUMPAD0 || w == 'F') command(ID_FIT);
        else if (w == '1' || w == VK_NUMPAD1) command(ID_ACTUAL);
        else if (w == 'I') command(ID_INFO);
        else if (w == VK_F11 || w == VK_RETURN) command(ID_FULL);
        else if (w == VK_ESCAPE) command(ID_CLOSE);
        return 0;
    }
    case WM_DROPFILES: {
        HDROP d = reinterpret_cast<HDROP>(w);
        std::wstring p(DragQueryFileW(d, 0, nullptr, 0) + 1, L'\0');
        p.resize(DragQueryFileW(d, 0, p.data(), UINT(p.size())));
        DragFinish(d);
        if (is_file(p)) open_file(p, true);
        return 0;
    }
    case WM_CLOSE:
        if (g_saving) { MessageBoxW(h, L"The image is still being saved. Please wait a moment.", kTitle, MB_ICONINFORMATION); return 0; }
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_WIN95_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    if (!ui::main_window(L"UwuViewerWnd", kTitle, wnd_proc, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, 1100, 760)) return 1;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);  // drawing goes before preparing other images
    for (int i = 0; i < 4; ++i) std::thread(worker).detach();
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 2) open_file(argv[1], true);
    ShowWindow(g_wnd, show);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ExitProcess(0);  // a worker may be in the middle of a large image; there is nothing left to save
}
