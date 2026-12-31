#pragma once
// Converts one file. Runs in a separate worker process (uwu_converter.exe --job ...), so that a damaged file
// or a full memory can never take the window down, and cancelling is immediate.
#include "uwu_export.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_NO_STDIO
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_ONLY_PNM
#include "stb_image.h"  // from cpp/, the same reader as codec_cli
#pragma GCC diagnostic pop

namespace uwu {

enum class Mode { Lossless, Lossy, JpegOnly, Decode };

struct Job {
    Mode mode = Mode::Lossless;
    Target target = Target::Auto;
    std::wstring in, out;
    double q = 12;
    bool tune = true, fast = false, verify = true, meta = true, replace = false;
    int threads = 0;
};

struct JobResult {
    uint64_t size = 0;
    std::wstring note, error;
};

// Metadata we can keep. `lost` is set when the PNG has text or HDR data that is not carried over.
inline Meta png_meta(const Bytes& f, bool& lost, bool& animated) {
    Meta m;
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    if (f.size() < 8 || std::memcmp(f.data(), sig, 8)) return m;
    for (size_t i = 8; i + 12 <= f.size();) {
        const size_t n = be32(&f[i]);
        if (n > f.size() - i - 12) break;
        const uint8_t *t = &f[i + 4], *d = t + 4;
        auto is = [&](const char* s) { return !std::memcmp(t, s, 4); };
        static const char xmpKey[] = "XML:com.adobe.xmp";
        if (is("eXIf")) m.exif.assign(d, d + n);
        else if (is("cICP") && n == 4) m.cicp.assign(d, d + n);
        else if (is("iCCP")) {
            const size_t k = strnlen(reinterpret_cast<const char*>(d), std::min<size_t>(n, 80));
            int len = 0;
            if (k + 2 < n)
                if (char* z = stbi_zlib_decode_malloc(reinterpret_cast<const char*>(d + k + 2), int(n - k - 2), &len)) {
                    m.icc.assign(z, z + len);
                    stbi_image_free(z);
                }
            if (m.icc.empty()) lost = true;
        } else if (is("iTXt") && n > sizeof(xmpKey) + 4 && !std::memcmp(d, xmpKey, sizeof(xmpKey)) && d[sizeof(xmpKey)] == 0) {
            const uint8_t *p = d + sizeof(xmpKey) + 2, *e = d + n;
            for (int k = 0; k < 2 && p < e; ++k) { while (p < e && *p) ++p; if (p < e) ++p; }
            m.xmp.assign(p, e);
        } else if (is("tEXt") || is("zTXt") || is("iTXt") || is("mDCV") || is("cLLI")) lost = true;
        else if (is("acTL")) animated = true;
        else if (is("IEND")) break;
        i += n + 12;
    }
    return m;
}

// Pictures above this get a small preview for Explorer, which would have to decode all of them otherwise.
constexpr uint64_t kPreviewFrom = 12000000;

// Puts a small preview into a packed JPEG. The packed data stays as it is. Without success the file is not changed:
// it is only harder to make a thumbnail of.
inline void add_jpeg_preview(const Api& a, const Bytes& jpg, Bytes& packed) {
    Picture s;
    if (packed.size() < 16 || uint64_t(le32(&packed[8])) * le32(&packed[12]) <= kPreviewFrom) return;
    if (FAILED(wic_decode(jpg.data(), jpg.size(), &CLSID_WICJpegDecoder, s, kPreviewSide)) || s.ch != 3) return;
    for (size_t i = 0, n = s.stride() * size_t(s.h); i < n; i += 3) std::swap(s.px.get()[i], s.px.get()[i + 2]);
    uwu_encode_params p{};
    p.struct_size = sizeof(p);
    p.width = s.w;
    p.height = s.h;
    p.channels = 3;
    p.q = 16;  // like the previews of the codec
    uint8_t* e = nullptr;
    size_t n = 0;
    if (a.encode(&p, s.px.get(), &e, &n) != 0) return;
    const Bytes image = chunk(a, e, n, "IMG ");
    a.free(e);
    if (image.empty()) return;
    // name, size, checksum over the file header, name, size and data; see section 4 of docs/BITSTREAM_SPEC.md
    Bytes c = {'p', 'r', 'e', 'v'};
    auto le = [&](uint32_t v) { for (int k = 0; k < 32; k += 8) c.push_back(uint8_t(v >> k)); };
    le(uint32_t(image.size()));
    le(crc32(image.data(), image.size(), crc32(c.data(), 8, crc32(packed.data(), 16))));
    c.insert(c.end(), image.begin(), image.end());
    packed.insert(packed.begin() + 16, c.begin(), c.end());
}

inline bool run_job(const Api& a, const Job& j, JobResult& r) {
    auto say = [&](const std::wstring& s) { r.note += (r.note.empty() ? L"" : L"; ") + s; };
    Bytes file, out;
    if (!read_file(j.in, file, r.error)) return false;

    if (j.mode == Mode::Decode) {
        bool jpg = false;
        if (FAILED(export_image(a, file, j.target, out, jpg, r.note, r.error))) return false;
        r.size = out.size();
        return write_file_safe(j.out, out.data(), out.size(), j.replace, r.error);
    }

    struct Buf {  // memory owned by codec_native.dll
        const Api& a;
        uint8_t* p = nullptr;
        size_t n = 0;
        ~Buf() { if (p) a.free(p); }
    };
    const bool jpeg = is_jpeg(file.data(), file.size());
    if (jpeg && j.mode != Mode::Lossy) {
        Buf enc{a}, back{a};
        if (a.pack_jpeg(file.data(), file.size(), &enc.p, &enc.n) != 0) { r.error = a.error(); return false; }
        out.assign(enc.p, enc.p + enc.n);
        add_jpeg_preview(a, file, out);
        if (j.verify) {
            if (a.unpack_jpeg(out.data(), out.size(), &back.p, &back.n) != 0 || back.n != file.size() || std::memcmp(back.p, file.data(), back.n)) {
                r.error = L"Check failed: the packed JPEG does not unpack to the original. Nothing was saved.";
                return false;
            }
            say(L"checked: unpacks to the same bytes");
        }
        r.size = out.size();
        return write_file_safe(j.out, out.data(), out.size(), j.replace, r.error);
    }
    if (j.mode == Mode::JpegOnly) { r.error = L"This is not a JPEG file."; return false; }

    const auto* fd = file.data();
    const int fn = int(file.size());  // read_file allows at most 512 MB
    const bool lossless = j.mode == Mode::Lossless;
    bool lost = false, animated = false;
    Meta meta = jpeg ? jpeg_meta(a, fd, file.size()) : png_meta(file, lost, animated);
    const bool deep = stbi_is_16_bit_from_memory(fd, fn);
    const int bytes = deep && lossless ? 2 : 1;
    if (deep && !lossless) say(L"reduced from 16 to 8 bits per colour");
    int w = 0, h = 0, ch = 0;
    std::unique_ptr<uint8_t, void (*)(void*)> px(
        bytes == 2 ? reinterpret_cast<uint8_t*>(stbi_load_16_from_memory(fd, fn, &w, &h, &ch, 0)) : stbi_load_from_memory(fd, fn, &w, &h, &ch, 0),
        stbi_image_free);
    if (!px) {
        const char* why = stbi_failure_reason();
        r.error = L"This image is damaged, or its type is not supported (" + to_wide(why ? why : "unknown format") + L").";
        return false;
    }
    Bytes().swap(file);
    const size_t n = size_t(w) * size_t(h);
    uint8_t* d = px.get();
    if (ch == 2 || ch == 4) {  // leave out a transparency channel that is not used
        const size_t s = size_t(ch * bytes), keep = s - size_t(bytes);
        bool opaque = true;
        for (size_t i = 0; opaque && i < n; ++i)
            for (size_t k = keep; k < s; ++k) opaque = opaque && d[i * s + k] == 255;
        if (opaque) {
            for (size_t i = 0; i < n; ++i) std::memmove(d + i * keep, d + i * s, keep);
            --ch;
        }
    }

    const char* space = ch <= 2 ? "GRAY" : "RGB ";
    if (!meta.icc.empty() && (meta.icc.size() < 128 || std::memcmp(&meta.icc[16], space, 4))) { meta.icc.clear(); lost = true; }
    if (!j.meta) meta = {};
    if (lost && j.meta) say(L"some text or colour information of the original was not kept");
    if (animated) say(L"only the first picture of the animation");
    uwu_encode_params p{};
    p.struct_size = sizeof(p);
    p.width = w;
    p.height = h;
    p.channels = ch;
    p.bit_depth = bytes * 8;
    p.lossless = lossless;
    p.q = j.q;
    p.preset = j.fast ? UWU_PRESET_FAST : UWU_PRESET_DEFAULT;
    p.tune = j.tune;
    p.threads = j.threads;
    p.preview = n > kPreviewFrom ? kPreviewSide : 0;
    p.verify = j.verify && !lossless;  // lossless is compared with the source pixels below
    auto blob = [](const Bytes& b, const uint8_t*& ptr, uint64_t& size) { if (!b.empty()) { ptr = b.data(); size = b.size(); } };
    blob(meta.icc, p.icc, p.icc_size);
    blob(meta.exif, p.exif, p.exif_size);
    blob(meta.xmp, p.xmp, p.xmp_size);
    if (!meta.cicp.empty()) { p.has_cicp = 1; std::memcpy(p.cicp, meta.cicp.data(), 4); }
    Buf enc{a};
    if (a.encode(&p, d, &enc.p, &enc.n) != 0) { r.error = a.error(); return false; }
    if (j.verify && lossless) {
        uwu_image o{};
        o.struct_size = sizeof(o);
        bool same = a.decode(enc.p, enc.n, 0, 0, 0, &o) == 0;
        if (same) {
            same = o.width == w && o.height == h && o.channels == ch && o.size == n * size_t(ch * bytes) && !std::memcmp(o.pixels, d, size_t(o.size));
            a.free(o.pixels);
        }
        if (!same) { r.error = L"Check failed: the result does not give back the same pixels. Nothing was saved."; return false; }
        say(L"checked: every pixel is identical");
    } else if (j.verify) say(L"checked: the file opens correctly");
    r.size = enc.n;
    return write_file_safe(j.out, enc.p, enc.n, j.replace, r.error);
}

} // namespace uwu
