#pragma once
// Shared by uwu_wic.dll, uwu_view.exe and uwu_converter.exe: loads codec_native.dll, opens every kind of
// .uwu file, and reads metadata. Header-only, no dependencies besides Windows.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <wincodec.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "uwu_any.h"  // from cpp/

namespace uwu {

constexpr uint64_t kMaxPixels = 134217728ULL;        // same limit as the codec
constexpr uint64_t kMaxPreviewPixels = 64000000ULL;  // for thumbnails, which nobody asked to decode
constexpr int kPreviewSide = 512;                    // of the small preview the converter puts into large files
constexpr uint64_t kMaxFileBytes = 512ULL * 1024 * 1024;

using Bytes = std::vector<uint8_t>;

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ~ComPtr() { reset(); }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** put() { reset(); return &p_; }
    void attach(T* p) { reset(); p_ = p; }
    void reset() { if (p_) { p_->Release(); p_ = nullptr; } }
private:
    T* p_ = nullptr;
};

// ---- paths and files -------------------------------------------------------------------------------------

inline std::wstring module_path(HMODULE mod) {
    std::wstring s(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(mod, s.data(), DWORD(s.size()));
        if (n == 0) return L"";
        if (n < s.size()) { s.resize(n); return s; }
        if (s.size() >= 32768) return L"";
        s.resize(s.size() * 2);
    }
}

inline std::wstring dir_of(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"." : p.substr(0, k);
}
inline std::wstring name_of(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? p : p.substr(k + 1);
}
inline std::wstring ext_of(const std::wstring& p) {  // lower case, with the dot
    std::wstring n = name_of(p);
    size_t k = n.find_last_of(L'.');
    if (k == std::wstring::npos) return L"";
    n = n.substr(k);
    CharLowerBuffW(n.data(), DWORD(n.size()));
    return n;
}
inline std::wstring stem_of(const std::wstring& p) {
    std::wstring n = name_of(p);
    size_t k = n.find_last_of(L'.');
    return k == std::wstring::npos || k == 0 ? n : n.substr(0, k);
}

inline std::wstring full_path(const std::wstring& p) {
    DWORD n = GetFullPathNameW(p.c_str(), 0, nullptr, nullptr);
    if (!n) return p;
    std::wstring s(n, L'\0');
    n = GetFullPathNameW(p.c_str(), n, s.data(), nullptr);
    s.resize(n);
    return s;
}

// Form that also works for paths longer than 260 characters.
inline std::wstring lp(const std::wstring& path) {
    if (path.rfind(L"\\\\?\\", 0) == 0 || path.rfind(L"\\\\.\\", 0) == 0) return path;
    std::wstring f = full_path(path);
    if (f.rfind(L"\\\\?\\", 0) == 0 || f.rfind(L"\\\\.\\", 0) == 0) return f;
    if (f.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + f.substr(2);
    return L"\\\\?\\" + f;
}

inline bool is_file(const std::wstring& p) {
    DWORD a = GetFileAttributesW(lp(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
inline bool is_dir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(lp(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
inline uint64_t file_size(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(lp(p).c_str(), GetFileExInfoStandard, &d)) return 0;
    return (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}

inline bool make_dirs(const std::wstring& dir) {
    if (dir.empty() || is_dir(dir)) return true;
    std::wstring parent = dir_of(dir);
    if (parent != dir && parent.size() > 2 && !make_dirs(parent)) return false;
    return CreateDirectoryW(lp(dir).c_str(), nullptr) || GetLastError() == ERROR_ALREADY_EXISTS;
}

inline std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(std::max(n, 0)), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
inline std::wstring to_wide(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(std::max(n, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

inline std::wstring win_error(DWORD e) {
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, e, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    std::wstring s = n ? std::wstring(buf, n) : L"Error " + std::to_wstring(e);
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
    return s;
}

inline bool read_file(const std::wstring& path, Bytes& out, std::wstring& err, uint64_t limit = kMaxFileBytes) {
    HANDLE h = CreateFileW(lp(path).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"Cannot open the file: " + win_error(GetLastError()); return false; }
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) != 0;
    if (!ok) err = L"Cannot read the file: " + win_error(GetLastError());
    else if (sz.QuadPart == 0) { err = L"The file is empty."; ok = false; }
    else if (uint64_t(sz.QuadPart) > limit) { err = L"The file is too large."; ok = false; }
    if (ok) {
        try { out.resize(size_t(sz.QuadPart)); } catch (...) { err = L"Not enough memory."; ok = false; }
    }
    for (size_t at = 0; ok && at < out.size();) {
        DWORD got = 0;
        if (!ReadFile(h, out.data() + at, DWORD(std::min<size_t>(out.size() - at, 1u << 24)), &got, nullptr) || !got) {
            err = L"Cannot read the file: " + win_error(GetLastError());
            ok = false;
        }
        at += got;
    }
    CloseHandle(h);
    return ok;
}

// Writes next to the target under a temporary name first, so a crash or full disk never leaves half a file
// under the real name. Without `replace` an existing file makes it fail.
inline bool write_file_safe(const std::wstring& path, const uint8_t* data, size_t len, bool replace, std::wstring& err) {
    const std::wstring tmp = dir_of(path) + L"\\~uwu" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                             std::to_wstring(GetTickCount64()) + L".tmp";
    HANDLE h = CreateFileW(lp(tmp).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = L"Cannot write to this folder: " + win_error(GetLastError()); return false; }
    DWORD e = 0;
    for (size_t at = 0; !e && at < len;) {
        DWORD put = 0;
        if (!WriteFile(h, data + at, DWORD(std::min<size_t>(len - at, 1u << 24)), &put, nullptr) || !put)
            e = GetLastError() ? GetLastError() : ERROR_WRITE_FAULT;
        at += put;
    }
    CloseHandle(h);
    if (!e && !MoveFileExW(lp(tmp).c_str(), lp(path).c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)) e = GetLastError();
    if (e) {
        DeleteFileW(lp(tmp).c_str());
        err = e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS ? L"A file with this name already exists."
                                                                 : L"Cannot write the file: " + win_error(e);
        return false;
    }
    return true;
}

// ---- codec_native.dll ------------------------------------------------------------------------------------

struct Api {
    codec_last_error_fn last_error = nullptr;
    codec_free_fn free = nullptr;
    uwu_info_any_fn info = nullptr;
    uwu_decode_any_fn decode = nullptr;
    uwu_decode_preview_fn decode_preview = nullptr;
    uwu_anim_open_fn anim_open = nullptr;
    uwu_anim_next_fn anim_next = nullptr;
    uwu_anim_close_fn anim_close = nullptr;
    uwu_encode_fn encode = nullptr;
    uwu_pack_jpeg_fn pack_jpeg = nullptr;
    uwu_unpack_jpeg_fn unpack_jpeg = nullptr;
    uwu_get_chunk_fn get_chunk = nullptr;
    uwu_jpeg_metadata_fn jpeg_metadata = nullptr;

    std::wstring error() const {
        const char* e = last_error();
        return e && *e ? to_wide(e) : L"unknown codec error";
    }
};

template <typename Fn>
inline bool load_sym(HMODULE mod, const char* name, Fn& out) {
    FARPROC fp = GetProcAddress(mod, name);
    if (!fp) return false;
    static_assert(sizeof(Fn) == sizeof(FARPROC));
    std::memcpy(&out, &fp, sizeof(out));
    return true;
}

// Loads codec_native.dll from the folder of `self` (or ..\..\cpp in the source tree). Never searches PATH.
inline const Api* api(HMODULE self = nullptr) {
    static SRWLOCK lock = SRWLOCK_INIT;
    static Api a;
    static bool loaded = false;
    AcquireSRWLockExclusive(&lock);
    if (!loaded) {
        const std::wstring dir = dir_of(module_path(self));
        for (const wchar_t* rel : {L"\\codec_native.dll", L"\\..\\..\\cpp\\codec_native.dll"}) {
            HMODULE m = LoadLibraryExW((dir + rel).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!m) continue;
            loaded = load_sym(m, "codec_last_error", a.last_error) && load_sym(m, "codec_free", a.free) &&
                     load_sym(m, "uwu_info_any_c", a.info) && load_sym(m, "uwu_decode_any_c", a.decode) &&
                     load_sym(m, "uwu_decode_preview_c", a.decode_preview) && load_sym(m, "uwu_anim_open_c", a.anim_open) &&
                     load_sym(m, "uwu_anim_next_c", a.anim_next) && load_sym(m, "uwu_anim_close_c", a.anim_close) &&
                     load_sym(m, "uwu_encode_c", a.encode) && load_sym(m, "uwu_pack_jpeg_c", a.pack_jpeg) &&
                     load_sym(m, "uwu_unpack_jpeg_c", a.unpack_jpeg) && load_sym(m, "uwu_get_chunk_c", a.get_chunk) &&
                     load_sym(m, "uwu_jpeg_metadata_c", a.jpeg_metadata);
            if (loaded) break;
            FreeLibrary(m);
        }
    }
    ReleaseSRWLockExclusive(&lock);
    return loaded ? &a : nullptr;
}

// ---- metadata --------------------------------------------------------------------------------------------

inline uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline bool is_uwu(const uint8_t* p, size_t n) { return p && n >= 16 && std::memcmp(p, "UWU1", 4) == 0; }
inline bool is_jpeg(const uint8_t* p, size_t n) { return p && n > 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF; }

struct Meta {
    Bytes exif;  // TIFF block, without the "Exif\0\0" prefix
    Bytes xmp, icc;
    Bytes cicp;  // 4 bytes: HDR or wide-gamut colour description
    bool empty() const { return exif.empty() && xmp.empty() && icc.empty() && cicp.empty(); }
};

inline Meta jpeg_meta(const Api& a, const uint8_t* d, size_t n) {
    Meta m;
    uint8_t* p = nullptr;
    size_t len = 0;
    if (a.jpeg_metadata(d, n, &p, &len) != 0 || !p) return m;
    for (size_t i = 0; i + 8 <= len;) {
        const size_t k = le32(p + i + 4);
        if (k > len - i - 8) break;
        Bytes* b = !std::memcmp(p + i, "exif", 4) ? &m.exif : !std::memcmp(p + i, "xmp ", 4) ? &m.xmp : !std::memcmp(p + i, "iccp", 4) ? &m.icc : nullptr;
        if (b) b->assign(p + i + 8, p + i + 8 + k);
        i += 8 + k;
    }
    a.free(p);
    return m;
}

inline Bytes chunk(const Api& a, const uint8_t* blob, size_t len, const char* name) {
    uint8_t* p = nullptr;
    size_t n = 0;
    Bytes b;
    if (a.get_chunk(blob, len, name, &p, &n) == 0 && p) { b.assign(p, p + n); a.free(p); }
    return b;
}

// Marks a TIFF block as upright, after the pixels were turned.
inline void exif_set_upright(Bytes& t) {
    if (t.size() < 8 || (std::memcmp(t.data(), "II", 2) && std::memcmp(t.data(), "MM", 2))) return;
    const bool be = t[0] == 'M';
    auto u16 = [&](size_t o) { return be ? uint32_t(t[o]) << 8 | t[o + 1] : uint32_t(t[o]) | uint32_t(t[o + 1]) << 8; };
    const uint64_t ifd = be ? be32(&t[4]) : le32(&t[4]);
    if (ifd + 2 > t.size()) return;
    for (uint32_t i = 0, cnt = u16(size_t(ifd)); i < cnt; ++i) {
        const size_t e = size_t(ifd) + 2 + size_t(i) * 12;
        if (e + 12 > t.size()) return;
        if (u16(e) == 0x0112) { t[e + 8] = be ? 0 : 1; t[e + 9] = be ? 1 : 0; return; }
    }
}

inline bool icc_is_rgb(const Bytes& icc) { return icc.size() > 128 && std::memcmp(&icc[16], "RGB ", 4) == 0; }

// ---- decoding --------------------------------------------------------------------------------------------

// Pixels are B,G,R or B,G,R,A (straight alpha), 8 bits, rows tightly packed.
struct Picture {
    int w = 0, h = 0, ch = 3;
    int fullW = 0, fullH = 0;  // size of the real image when this is only its small preview
    int orientation = 1;       // EXIF value; the pixels are as stored in the file
    int bits = 8;              // bit depth in the file
    int frames = 1;
    bool alpha = false;        // the file has transparency
    double dpiX = 96, dpiY = 96;
    int payload = UWU_PAYLOAD_UNKNOWN;
    std::shared_ptr<uint8_t> px;
    Meta meta;
    Bytes jpeg;                // the original file, for UWU_PAYLOAD_JPEG
    size_t stride() const { return size_t(w) * size_t(ch); }
};

inline std::shared_ptr<uint8_t> alloc_px(uint64_t n) {
    return std::shared_ptr<uint8_t>(static_cast<uint8_t*>(std::malloc(size_t(n ? n : 1))), std::free);
}

// Decodes any stream Windows itself can read into 24-bit BGR, or 32-bit BGRA when it may have transparency.
// `clsid` picks one decoder; the packed-JPEG path uses it so that it can never call back into uwu_wic.dll.
// maxSide: shrink to this longest side while reading, which is quick and needs little memory for JPEG.
inline HRESULT wic_decode(const uint8_t* data, size_t len, const CLSID* clsid, Picture& pic, UINT maxSide = 0) {
    if (!data || !len || len > 0xFFFFFFFFu) return WINCODEC_ERR_BADIMAGE;
    ComPtr<IStream> st;
    st.attach(SHCreateMemStream(data, UINT(len)));
    ComPtr<IWICImagingFactory> fac;
    if (!st) return E_OUTOFMEMORY;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(fac.put()));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapDecoder> dec;
    if (clsid) {
        hr = CoCreateInstance(*clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dec.put()));
        if (SUCCEEDED(hr)) hr = dec->Initialize(st.get(), WICDecodeMetadataCacheOnDemand);
    } else {
        hr = fac->CreateDecoderFromStream(st.get(), nullptr, WICDecodeMetadataCacheOnDemand, dec.put());
    }
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameDecode> fr;
    if (FAILED(hr = dec->GetFrame(0, fr.put()))) return hr;
    UINT w = 0, h = 0;
    if (FAILED(hr = fr->GetSize(&w, &h))) return hr;
    if (!w || !h || (!maxSide && uint64_t(w) * h > kMaxPixels)) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    IWICBitmapSource* src = fr.get();
    ComPtr<IWICBitmapScaler> small;
    if (const UINT side = std::max(w, h); maxSide && side > maxSide) {
        w = std::max(1u, UINT((uint64_t(w) * maxSide + side / 2) / side));
        h = std::max(1u, UINT((uint64_t(h) * maxSide + side / 2) / side));
        if (FAILED(hr = fac->CreateBitmapScaler(small.put())) || FAILED(hr = small->Initialize(src, w, h, WICBitmapInterpolationModeFant))) return hr;
        src = small.get();
    }
    double dx = 0, dy = 0;
    if (SUCCEEDED(fr->GetResolution(&dx, &dy)) && dx > 0 && dy > 0) { pic.dpiX = dx; pic.dpiY = dy; }
    WICPixelFormatGUID pf{};
    if (FAILED(hr = fr->GetPixelFormat(&pf))) return hr;
    const bool jpegLike = clsid || IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR) || IsEqualGUID(pf, GUID_WICPixelFormat8bppGray);
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(hr = fac->CreateFormatConverter(conv.put()))) return hr;
    hr = conv->Initialize(src, jpegLike ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA,
                          WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return hr;
    pic.w = int(w);
    pic.h = int(h);
    pic.ch = jpegLike ? 3 : 4;
    const uint64_t total = uint64_t(pic.stride()) * h;
    if (total > 0xFFFFFFFFu) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    if (!(pic.px = alloc_px(total))) return E_OUTOFMEMORY;
    return conv->CopyPixels(nullptr, UINT(pic.stride()), UINT(total), pic.px.get());
}

// Calls fn(from, to) for all of 0..n, on several threads when there is enough work (counted in pixels).
template <typename Fn>
inline void in_bands(int n, uint64_t pixels, const Fn& fn) {
    const int k = pixels < 500000 ? 1 : int(std::clamp<int64_t>(std::thread::hardware_concurrency(), 1, std::clamp(n, 1, 16)));
    std::vector<std::thread> th;
    int i = 1;
    try { for (th.reserve(size_t(k)); i < k; ++i) th.emplace_back([&fn, n, k, i] { fn(int(int64_t(n) * i / k), int(int64_t(n) * (i + 1) / k)); }); }
    catch (...) {}  // no more threads: the rest is done here
    fn(0, n / k);
    if (i < k) fn(int(int64_t(n) * i / k), n);
    for (auto& t : th) t.join();
}

template <int C>
inline void copy_turned(const uint8_t* s0, ptrdiff_t dx, ptrdiff_t dy, uint8_t* out, int W, int from, int to) {
    for (int y0 = from; y0 < to; y0 += 32)  // small squares keep both sides in the cache
        for (int x0 = 0; x0 < W; x0 += 32)
            for (int y = y0, y1 = std::min(to, y0 + 32), x1 = std::min(W, x0 + 32); y < y1; ++y) {
                const uint8_t* s = s0 + y * dy + x0 * dx;
                uint8_t* d = out + (size_t(y) * W + x0) * C;
                for (int x = x0; x < x1; ++x, s += dx, d += C) std::memcpy(d, s, C);
            }
}

// Bakes the EXIF orientation into the pixels.
inline bool make_upright(Picture& p) {
    const int o = p.orientation;
    if (o < 2 || o > 8 || !p.px) return true;
    const bool swap = o >= 5;
    const int W = swap ? p.h : p.w, H = swap ? p.w : p.h;
    auto out = alloc_px(uint64_t(W) * H * p.ch);
    if (!out) return false;
    const bool fromRight = o == 2 || o == 3 || o == 7 || o == 8, fromBottom = o == 3 || o == 4 || o == 6 || o == 7;
    const ptrdiff_t sx = fromRight ? -p.ch : p.ch, sy = fromBottom ? -ptrdiff_t(p.stride()) : ptrdiff_t(p.stride());
    const uint8_t* s0 = p.px.get() + (fromRight ? size_t(p.w - 1) * p.ch : 0) + (fromBottom ? size_t(p.h - 1) * p.stride() : 0);
    const ptrdiff_t dx = swap ? sy : sx, dy = swap ? sx : sy;
    in_bands(H, uint64_t(W) * H, [&](int from, int to) {
        if (p.ch == 4) copy_turned<4>(s0, dx, dy, out.get(), W, from, to);
        else copy_turned<3>(s0, dx, dy, out.get(), W, from, to);
    });
    p.px = std::move(out);
    p.w = W;
    p.h = H;
    if (swap) { std::swap(p.dpiX, p.dpiY); std::swap(p.fullW, p.fullH); }
    p.orientation = 1;
    return true;
}

inline HRESULT fail(std::wstring* err, HRESULT hr, const std::wstring& text) {
    if (err) *err = text;
    return hr;
}

struct DecodeOptions {
    bool preview = false;  // nobody asked to open this file: refuse near-empty files that claim a huge size
    bool pixels = true;    // false: packed JPEGs come back as `jpeg` only
};

// Everything about a .uwu file except its pixels. `i` gets the codec's own description.
inline HRESULT describe(const Api& a, const uint8_t* blob, size_t len, Picture& pic, uwu_image& i, std::wstring* err = nullptr) {
    pic = Picture{};
    if (!is_uwu(blob, len)) return fail(err, WINCODEC_ERR_BADHEADER, L"This is not a .uwu image, or it was made by an incompatible version.");
    i = uwu_image{};
    i.struct_size = sizeof(i);
    if (a.info(blob, len, &i) != 0) return fail(err, WINCODEC_ERR_BADIMAGE, a.error());
    pic.fullW = i.full_width ? i.full_width : i.width;
    pic.fullH = i.full_height ? i.full_height : i.height;
    pic.bits = i.bit_depth;
    pic.frames = std::max(1, i.frame_count);
    pic.payload = i.payload;
    pic.alpha = i.flags & UWU_HAS_ALPHA;
    pic.orientation = i.orientation >= 1 && i.orientation <= 8 ? i.orientation : 1;
    if (i.flags & UWU_HAS_EXIF) pic.meta.exif = chunk(a, blob, len, "exif");
    if (i.flags & UWU_HAS_XMP) pic.meta.xmp = chunk(a, blob, len, "xmp ");
    if (i.flags & UWU_HAS_ICC) pic.meta.icc = chunk(a, blob, len, "iccp");
    if (i.flags & UWU_HAS_CICP) pic.meta.cicp.assign(i.cicp, i.cicp + 4);
    return S_OK;
}

// Opens any .uwu file held in memory.
inline HRESULT decode(const Api& a, const uint8_t* blob, size_t len, const DecodeOptions& opt, Picture& pic, std::wstring* err = nullptr) {
    uwu_image i{};
    if (const HRESULT hr = describe(a, blob, len, pic, i, err); FAILED(hr)) return hr;
    uwu_image o{};
    o.struct_size = sizeof(o);
    const uint32_t flags = opt.preview ? UWU_DECODE_UNTRUSTED : 0;
    const uint64_t limit = opt.preview ? kMaxPreviewPixels : kMaxPixels;
    if (i.payload == UWU_PAYLOAD_JPEG) {
        if (a.decode(blob, len, 0, limit, flags | UWU_DECODE_JPEG_BYTES, &o) != 0) return fail(err, WINCODEC_ERR_BADIMAGE, a.error());
        std::unique_ptr<uint8_t, codec_free_fn> hold(o.pixels, a.free);
        pic.jpeg.assign(o.pixels, o.pixels + o.size);
        hold.reset();
        pic.meta = jpeg_meta(a, pic.jpeg.data(), pic.jpeg.size());
        if (!opt.pixels) return S_OK;
        HRESULT hr = wic_decode(pic.jpeg.data(), pic.jpeg.size(), &CLSID_WICJpegDecoder, pic);
        return FAILED(hr) ? fail(err, hr, L"The JPEG inside this file could not be decoded.") : S_OK;
    }

    const uint32_t px = flags | UWU_DECODE_8BIT | UWU_DECODE_BGR | (pic.alpha ? UWU_DECODE_RGBA : UWU_DECODE_RGB);
    if (a.decode(blob, len, 0, limit, px, &o) != 0) return fail(err, WINCODEC_ERR_BADIMAGE, a.error());
    pic.px = std::shared_ptr<uint8_t>(o.pixels, a.free);
    pic.w = o.width;
    pic.h = o.height;
    pic.ch = o.channels;
    if (!pic.px || pic.w <= 0 || pic.h <= 0 || pic.ch != (pic.alpha ? 4 : 3) || o.bit_depth != 8 || o.stride != pic.stride())
        return fail(err, WINCODEC_ERR_BADIMAGE, L"Unexpected answer from codec_native.dll.");
    return S_OK;
}

// The small preview stored in the file. The first kPreviewBytes of the file are enough. Transparent parts are white.
constexpr size_t kPreviewBytes = 512 * 1024;
inline bool decode_preview(const Api& a, const uint8_t* blob, size_t len, Picture& pic) {
    pic = Picture{};
    uwu_image o{};
    o.struct_size = sizeof(o);
    if (!is_uwu(blob, len) || a.decode_preview(blob, len, UWU_DECODE_8BIT | UWU_DECODE_BGR | UWU_DECODE_RGB, &o) != 0) return false;
    pic.px = std::shared_ptr<uint8_t>(o.pixels, a.free);
    pic.w = o.width;
    pic.h = o.height;
    pic.ch = o.channels;
    pic.fullW = o.full_width;
    pic.fullH = o.full_height;
    pic.alpha = blob[5] == 2 || blob[5] == 4;  // of the real image
    pic.orientation = o.orientation >= 1 && o.orientation <= 8 ? o.orientation : 1;
    return pic.px && pic.w > 0 && pic.h > 0 && pic.ch == 3 && o.stride == pic.stride();
}

} // namespace uwu
