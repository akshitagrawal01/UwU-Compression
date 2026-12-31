#include "codec_any.hpp"
#include "codec6.hpp"
#include "codec_hbd.hpp"
#include "codec_jpeg_ll.hpp"
#include "codec_ll.hpp"
#include "codec_payload.hpp"
#include "codec_thread.hpp"

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <stdexcept>
#include <string>

// JPEG pixels for hosts without a JPEG decoder of their own. UWU_NO_JPEG_PIXELS leaves it out; packed
// JPEG files then always come back as the original .jpg file.
#if !defined(UWU_NO_JPEG_PIXELS)
#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#include "stb_image.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#endif

namespace codec_any {
namespace {

using codec_box::File;
using codec_box::FileKind;
using codec_box::Header;
using codec_box::View;
using codec_box::get_u32;
using codec_box::put_u32;
using codec_payload::Kind;

constexpr uint64_t MAX_PIXELS = codec_ll::MAX_PIXELS;
constexpr int MIN_TILE = 64;
constexpr int MAX_FRAMES = 65535;
constexpr size_t FRAME_HEADER = 32;
constexpr size_t TILE_HEADER = 8;

// Limits for files nobody asked to open (thumbnails, web pages), see section 6 of the spec.
constexpr uint64_t UNTRUSTED_MAX_PIXELS = 64000000;
constexpr uint64_t UNTRUSTED_FREE_PIXELS = 16000000; // up to this size, no check against the file size
constexpr uint64_t UNTRUSTED_PIXELS_PER_BYTE = 4096;

[[noreturn]] void damaged(const char* what) { throw std::runtime_error(std::string("Damaged .uwu file: ") + what); }

int worker_count(int want, int jobs, int cap) {
    const int hw = int(std::max(1u, codec_rt::thread::hardware_concurrency()));
    return std::clamp(want > 0 ? want : std::min(hw, cap), 1, std::max(1, jobs));
}

// Runs fn(0..jobs-1) on up to `threads` threads; the first exception is passed on.
template <typename F>
void run_jobs(int jobs, int threads, F&& fn) {
    std::atomic<int> next{0};
    std::atomic<bool> failed{false};
    std::exception_ptr err;
    auto work = [&]() {
        for (int j; !failed.load() && (j = next.fetch_add(1)) < jobs;) {
            try { fn(j); } catch (...) { if (!failed.exchange(true)) err = std::current_exception(); }
        }
    };
    std::vector<codec_rt::thread> pool;
    try { for (int i = 1; i < threads; ++i) pool.emplace_back(work); } catch (...) {} // fewer threads is fine
    work();
    for (auto& t : pool) t.join();
    if (err) std::rethrow_exception(err);
}

// ---------------------------------------------------------------------------------------------------
// Output

void clear(uwu_image& out) {
    const uint32_t size = out.struct_size;
    if (size < sizeof(uwu_image)) throw std::invalid_argument("uwu_image.struct_size is not set");
    out = uwu_image{};
    out.struct_size = size;
}

struct Free { void operator()(uint8_t* p) const { std::free(p); } };

// Receives decoded blocks in full-image coordinates and writes the part inside the wanted rectangle,
// in the wanted pixel layout.
class Sink {
public:
    Sink(const Header& head, int x, int y, int w, int h, uint32_t flags)
        : x_(x), y_(y), w_(w), h_(h), gray_(head.channels <= 2), bgr_((flags & UWU_DECODE_BGR) != 0),
          in_max_((1u << head.depth) - 1) {
        if ((flags & UWU_DECODE_RGB) && (flags & UWU_DECODE_RGBA)) throw std::invalid_argument("Choose RGB or RGBA, not both");
        nc_ = (flags & UWU_DECODE_RGBA) ? 4 : (flags & UWU_DECODE_RGB) ? 3 : head.channels;
        depth_ = (flags & UWU_DECODE_8BIT) ? 8 : head.depth;
        const uint64_t bytes = stride() * uint64_t(h);
        if (bytes > SIZE_MAX / 2) throw std::bad_alloc();
        buf_.reset(static_cast<uint8_t*>(std::malloc(size_t(bytes))));
        if (!buf_) throw std::bad_alloc();
    }
    uint64_t stride() const { return uint64_t(w_) * uint64_t(nc_) * (depth_ > 8 ? 2 : 1); }

    // color: cstep samples per pixel, the first (gray) or the first three are used. alpha may be null.
    template <typename T>
    void put(int bx, int by, int bw, int bh, const T* color, int cstep, const T* alpha, int astep) {
        if (depth_ == 8) put_as<uint8_t>(bx, by, bw, bh, color, cstep, alpha, astep);
        else put_as<uint16_t>(bx, by, bw, bh, color, cstep, alpha, astep);
    }

    // The memory of the result, if it takes 8-bit RGB pixels of the whole w x h image as they are.
    uint8_t* direct_rgb(int w, int h) {
        return !x_ && !y_ && w_ == w && h_ == h && nc_ == 3 && depth_ == 8 && in_max_ == 255 && !gray_ && !bgr_ ? buf_.get() : nullptr;
    }

    void finish(uwu_image& out) {
        out.width = w_;
        out.height = h_;
        out.channels = nc_;
        out.bit_depth = depth_;
        out.stride = stride();
        out.size = stride() * uint64_t(h_);
        out.pixels = buf_.release();
    }

private:
    template <typename O, typename T>
    void put_as(int bx, int by, int bw, int bh, const T* color, int cstep, const T* alpha, int astep) {
        const int x0 = std::max(bx, x_), x1 = std::min(bx + bw, x_ + w_);
        const int y0 = std::max(by, y_), y1 = std::min(by + bh, y_ + h_);
        if (x0 >= x1) return;
        const uint32_t out_max = (1u << depth_) - 1;
        const bool scale = out_max != in_max_;
        auto conv = [&](T v) { return scale ? O((uint32_t(v) * out_max + in_max_ / 2) / in_max_) : O(v); };
        const bool color_out = nc_ >= 3;
        const int r = bgr_ ? 2 : 0, b = 2 - r;
        const int gi = gray_ ? 0 : 1, bi = gray_ ? 0 : 2;
        const int ai = nc_ == 2 ? 1 : nc_ == 4 ? 3 : -1;
        for (int y = y0; y < y1; ++y) {
            O* d = reinterpret_cast<O*>(buf_.get() + stride() * uint64_t(y - y_)) + size_t(x0 - x_) * size_t(nc_);
            const size_t at = size_t(y - by) * size_t(bw) + size_t(x0 - bx);
            const T* c = color + at * size_t(cstep);
            const T* a = alpha ? alpha + at * size_t(astep) : nullptr;
            for (int x = x0; x < x1; ++x, d += nc_, c += cstep) {
                d[color_out ? r : 0] = conv(c[0]);
                if (color_out) { d[1] = conv(c[gi]); d[b] = conv(c[bi]); }
                if (ai >= 0) d[ai] = a ? conv(*a) : O(out_max);
                if (a) a += astep;
            }
        }
    }

    int x_, y_, w_, h_, nc_ = 0, depth_ = 8;
    bool gray_, bgr_;
    uint32_t in_max_;
    std::unique_ptr<uint8_t, Free> buf_;
};

// ---------------------------------------------------------------------------------------------------
// Image blocks: one colour payload plus an optional alpha payload

struct Plane {                  // 8-bit samples; step 1 = gray, 3 = RGB
    std::vector<uint8_t> px;
    int step = 3;
};

struct Block {
    int W = 0, H = 0;
    Plane color, alpha;         // 8-bit images; alpha.px is empty when opaque
    std::vector<uint16_t> deep; // more than 8 bits: all channels interleaved
};

void check_dims(View v, int W, int H) {
    uint32_t w = 0, h = 0;
    if (!codec_payload::dims(v.data, v.size, w, h)) damaged("unknown image data");
    if (w != uint32_t(W) || h != uint32_t(H)) damaged("image sizes do not match");
}

Plane decode_plane(View v, int W, int H, bool gray, bool lossy_ok, int threads) {
    check_dims(v, W, H);
    int h = 0, w = 0;
    Plane p;
    const Kind k = codec_payload::kind(v.data, v.size);
    if (k == Kind::V6 && lossy_ok) p.px = codec6::decode(v.data, v.size, h, w, threads);
    else if (k == Kind::LL) p.px = codec_ll::decode(v.data, v.size, h, w, threads);
    else if (k == Kind::HBD && gray) {
        codec_hbd::Info f = codec_hbd::read_info(v.data, v.size);
        if (f.channels != 1 || f.depth != 8) damaged("image data does not match the header");
        const auto deep = codec_hbd::decode(v.data, v.size, f, threads);
        p.px.assign(deep.begin(), deep.end());
        p.step = 1;
        h = f.H;
        w = f.W;
    } else damaged("image data does not match the header");
    if (h != H || w != W || p.px.size() != size_t(W) * size_t(H) * size_t(p.step)) damaged("image sizes do not match");
    return p;
}

Block decode_block(const Header& head, View color, View alpha, int W, int H, int threads) {
    Block b;
    b.W = W;
    b.H = H;
    const bool has_a = head.channels == 2 || head.channels == 4;
    if (alpha.data && (!has_a || head.depth > 8)) damaged("unexpected alpha data");
    if (head.depth > 8) {
        check_dims(color, W, H);
        codec_hbd::Info f = codec_hbd::read_info(color.data, color.size);
        if (f.channels != head.channels || f.depth != head.depth) damaged("image data does not match the header");
        b.deep = codec_hbd::decode(color.data, color.size, f, threads);
        return b;
    }
    if (alpha.data) check_dims(alpha, W, H);
    b.color = decode_plane(color, W, H, head.channels <= 2, true, threads);
    if (alpha.data) b.alpha = decode_plane(alpha, W, H, true, false, threads);
    return b;
}

void put_block(Sink& sink, const Header& head, const Block& b, int x, int y) {
    if (!b.deep.empty()) {
        const int nc = head.channels;
        sink.put(x, y, b.W, b.H, b.deep.data(), nc, nc == 2 || nc == 4 ? b.deep.data() + nc - 1 : nullptr, nc);
    } else {
        sink.put(x, y, b.W, b.H, b.color.px.data(), b.color.step, b.alpha.px.empty() ? nullptr : b.alpha.px.data(), b.alpha.step);
    }
}

// ---------------------------------------------------------------------------------------------------
// Tile grids

struct Grid {
    int tw = 0, th = 0, nx = 0, ny = 0;
    std::vector<std::pair<View, View>> tiles;
};

Grid read_grid(const Header& head, View v) {
    if (v.size < TILE_HEADER) damaged("tile table");
    const uint32_t tw = get_u32(v.data), th = get_u32(v.data + 4);
    if (tw < uint32_t(MIN_TILE) || th < uint32_t(MIN_TILE) || tw > 65535 || th > 65535) damaged("tile size");
    Grid g;
    g.tw = int(tw);
    g.th = int(th);
    g.nx = int((head.W + tw - 1) / tw);
    g.ny = int((head.H + th - 1) / th);
    const size_t n = size_t(g.nx) * size_t(g.ny); // at most 1024 * 1024
    if ((v.size - TILE_HEADER) / 8 < n) damaged("tile table");
    uint64_t pos = TILE_HEADER + n * 8;
    g.tiles.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* e = v.data + TILE_HEADER + i * 8;
        const uint64_t c = get_u32(e), a = get_u32(e + 4);
        if (c + a > v.size - pos) damaged("tile offsets");
        g.tiles.push_back({{v.data + pos, size_t(c)}, {a ? v.data + pos + c : nullptr, size_t(a)}});
        pos += c + a;
    }
    if (pos != v.size) damaged("tile offsets");
    return g;
}

// ---------------------------------------------------------------------------------------------------
// Animation: every frame changes one rectangle of the previous one

enum Op : uint8_t {
    OP_KEEP = 0,    // alpha only: unchanged
    OP_REPLACE = 1,
    OP_ADD = 2,     // new = old + data (mod 256)
    OP_KEY = 3      // colour only: pixels equal to the key keep the old value
};

struct Frame {
    int duration = 0, x = 0, y = 0, w = 0, h = 0;
    uint8_t op = 0, alpha_op = 0;
    uint8_t key[3] = {};
    View color, alpha;
};

struct Anim {
    int loops = 0;
    std::vector<Frame> frames;
};

Anim read_anim(const File& f) {
    const View a = f.need("ANIM").v;
    if (a.size != 8 || f.head.depth != 8) damaged("animation header");
    const uint32_t loops = get_u32(a.data), n = get_u32(a.data + 4);
    if (n == 0 || n > uint32_t(MAX_FRAMES) || loops > uint32_t(INT_MAX)) damaged("animation header");
    Anim out;
    out.loops = int(loops);
    const bool has_a = f.head.channels == 2 || f.head.channels == 4;
    for (const auto& c : f.chunks) {
        if (std::memcmp(c.name, "FRAM", 4) != 0) continue;
        if (c.v.size < FRAME_HEADER) damaged("frame header");
        const uint8_t* p = c.v.data;
        const uint32_t dur = get_u32(p), x = get_u32(p + 4), y = get_u32(p + 8), w = get_u32(p + 12), h = get_u32(p + 16);
        const uint64_t cs = get_u32(p + 28);
        Frame r;
        r.op = p[20];
        r.alpha_op = p[21];
        std::memcpy(r.key, p + 24, 3);
        if (dur > uint32_t(INT_MAX) || p[22] || p[23] || p[27]) damaged("frame header");
        if (w == 0 && h == 0) {
            if (x || y || r.op || r.alpha_op || c.v.size != FRAME_HEADER) damaged("empty frame");
        } else {
            if (w == 0 || h == 0 || uint64_t(x) + w > f.head.W || uint64_t(y) + h > f.head.H) damaged("frame rectangle");
            if (r.op < OP_REPLACE || r.op > OP_KEY || r.alpha_op > OP_ADD || (r.alpha_op && !has_a)) damaged("frame type");
            if (cs > c.v.size - FRAME_HEADER) damaged("frame size");
            r.color = {p + FRAME_HEADER, size_t(cs)};
            const size_t as = c.v.size - FRAME_HEADER - size_t(cs);
            if ((as != 0) != (r.alpha_op != OP_KEEP)) damaged("frame alpha");
            if (as) r.alpha = {p + FRAME_HEADER + cs, as};
        }
        r.duration = int(dur);
        r.x = int(x); r.y = int(y); r.w = int(w); r.h = int(h);
        out.frames.push_back(r);
    }
    if (out.frames.size() != n) damaged("frame count");
    const Frame& first = out.frames[0];
    if (first.w != int(f.head.W) || first.h != int(f.head.H) || first.op != OP_REPLACE) damaged("first frame");
    return out;
}

// canvas: nc interleaved 8-bit samples per pixel
void apply_frame(const Header& head, const Frame& f, std::vector<uint8_t>& canvas) {
    if (f.w == 0) return;
    const Block b = decode_block(head, f.color, f.alpha, f.w, f.h, 0);
    const int nc = head.channels, cn = nc <= 2 ? 1 : 3, cs = b.color.step, as = b.alpha.step;
    for (int y = 0; y < f.h; ++y) {
        uint8_t* d = canvas.data() + (size_t(f.y + y) * head.W + size_t(f.x)) * size_t(nc);
        const uint8_t* s = b.color.px.data() + size_t(y) * size_t(f.w) * size_t(cs);
        const uint8_t* a = f.alpha_op ? b.alpha.px.data() + size_t(y) * size_t(f.w) * size_t(as) : nullptr;
        for (int x = 0; x < f.w; ++x, d += nc, s += cs) {
            if (f.op == OP_ADD) for (int c = 0; c < cn; ++c) d[c] = uint8_t(d[c] + s[c]);
            else if (f.op == OP_REPLACE || std::memcmp(s, f.key, size_t(cn)) != 0) for (int c = 0; c < cn; ++c) d[c] = s[c];
            if (a) { d[nc - 1] = uint8_t(f.alpha_op == OP_ADD ? d[nc - 1] + *a : *a); a += as; }
        }
    }
}

std::vector<uint8_t> blank_canvas(const Header& head) {
    const size_t nc = size_t(head.channels);
    std::vector<uint8_t> c(size_t(head.W) * head.H * nc, 0);
    if (nc == 2 || nc == 4) for (size_t i = nc - 1; i < c.size(); i += nc) c[i] = 255;
    return c;
}

void put_canvas(Sink& sink, const Header& head, const std::vector<uint8_t>& canvas) {
    const int nc = head.channels;
    const uint8_t* a = nc == 2 || nc == 4 ? canvas.data() + nc - 1 : nullptr;
    sink.put(0, 0, int(head.W), int(head.H), canvas.data(), nc, a, nc);
}

// ---------------------------------------------------------------------------------------------------
// Decoding

void fill_info(const File& f, uwu_image& out) {
    const Header& h = f.head;
    out.width = out.full_width = int(h.W);
    out.height = out.full_height = int(h.H);
    out.channels = h.channels;
    out.bit_depth = h.depth;
    out.frame_count = 1;
    out.orientation = h.orientation;
    if (h.channels == 2 || h.channels == 4) out.flags |= UWU_HAS_ALPHA;
    if (f.find("iccp")) out.flags |= UWU_HAS_ICC;
    if (f.find("exif")) out.flags |= UWU_HAS_EXIF;
    if (f.find("xmp ")) out.flags |= UWU_HAS_XMP;
    if (f.find("prev")) out.flags |= UWU_HAS_PREVIEW;
    if (const auto* c = f.find("cicp"); c && c->v.size == 4) {
        out.flags |= UWU_HAS_CICP;
        std::memcpy(out.cicp, c->v.data, 4);
    }
    View first;
    switch (h.kind) {
        case FileKind::Image: first = f.need("IMG ").v; break;
        case FileKind::Tiled: {
            const Grid g = read_grid(h, f.need("TILE").v);
            out.flags |= UWU_IS_TILED;
            out.tile_width = g.tw;
            out.tile_height = g.th;
            first = g.tiles[0].first;
            break;
        }
        case FileKind::Animation: {
            const Anim a = read_anim(f);
            out.flags |= UWU_IS_ANIMATED;
            out.frame_count = int(a.frames.size());
            out.loop_count = a.loops;
            out.duration_ms = a.frames[0].duration;
            first = a.frames[0].color;
            break;
        }
        case FileKind::Jpeg: first = f.need("JPEG").v; break;
    }
    const Kind k = codec_payload::kind(first.data, first.size);
    if ((k == Kind::Jpeg) != (h.kind == FileKind::Jpeg) || k == Kind::Unknown) damaged("unknown image data");
    out.payload = int(k);
}

void check_size(uint64_t px, size_t len, uint64_t max_pixels, uint32_t flags) {
    if (max_pixels == 0 || max_pixels > MAX_PIXELS) max_pixels = MAX_PIXELS;
    if (flags & UWU_DECODE_UNTRUSTED) {
        max_pixels = std::min(max_pixels, UNTRUSTED_MAX_PIXELS);
        if (px > UNTRUSTED_FREE_PIXELS && px / UNTRUSTED_PIXELS_PER_BYTE > len)
            throw std::runtime_error("The image is far larger than its file suggests; refused");
    }
    if (px > max_pixels)
        throw std::runtime_error("The image has " + std::to_string(px) + " pixels, more than the limit of " + std::to_string(max_pixels));
}

void copy_out(const std::vector<uint8_t>& v, uwu_image& out) {
    out.pixels = static_cast<uint8_t*>(std::malloc(v.size() ? v.size() : 1));
    if (!out.pixels) throw std::bad_alloc();
    if (!v.empty()) std::memcpy(out.pixels, v.data(), v.size());
    out.size = v.size();
    out.stride = 0;
}

std::vector<uint8_t> restore_jpeg(const File& f) {
    if (f.head.kind != FileKind::Jpeg) throw std::invalid_argument("This .uwu file does not hold a packed JPEG file");
    const View v = f.need("JPEG").v;
    return codec_jpeg_ll::decode(v.data, v.size);
}

struct Rect { int x, y, w, h; };

// Decodes one frame of any kind of file into out.
void render(const File& f, size_t len, int frame, const Rect* want, uint64_t max_pixels, uint32_t flags, uwu_image& out) {
    const Header& head = f.head;
    fill_info(f, out);
    if (frame < 0 || frame >= out.frame_count) throw std::invalid_argument("There is no such frame");
    Rect r{0, 0, int(head.W), int(head.H)};
    if (want) {
        r = *want;
        if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || r.w > int(head.W) - r.x || r.h > int(head.H) - r.y)
            throw std::invalid_argument("The region is outside the image");
    }
    if (head.kind == FileKind::Tiled) {
        // Only the tiles are held in memory besides the result, so the limits apply to those
        const Grid g = read_grid(head, f.need("TILE").v);
        const int x0 = r.x / g.tw, x1 = (r.x + r.w - 1) / g.tw, y0 = r.y / g.th, y1 = (r.y + r.h - 1) / g.th;
        const int nx = x1 - x0 + 1, n = nx * (y1 - y0 + 1);
        check_size(std::max(uint64_t(r.w) * uint64_t(r.h),
                            uint64_t(std::min(g.tw, int(head.W))) * uint64_t(std::min(g.th, int(head.H)))), len, max_pixels, flags);
        Sink sink(head, r.x, r.y, r.w, r.h, flags);
        run_jobs(n, worker_count(0, n, 4), [&](int i) {
            const int tx = x0 + i % nx, ty = y0 + i / nx;
            const auto& t = g.tiles[size_t(ty) * size_t(g.nx) + size_t(tx)];
            const int W = std::min(g.tw, int(head.W) - tx * g.tw), H = std::min(g.th, int(head.H) - ty * g.th);
            put_block(sink, head, decode_block(head, t.first, t.second, W, H, 1), tx * g.tw, ty * g.th);
        });
        sink.finish(out);
        return;
    }
    check_size(uint64_t(head.W) * head.H, len, max_pixels, flags);
    if (head.kind == FileKind::Jpeg) {
        const auto jpg = restore_jpeg(f);
#if !defined(UWU_NO_JPEG_PIXELS)
        if (!(flags & UWU_DECODE_JPEG_BYTES)) {
            int w = 0, h = 0, n = 0;
            const int size = int(std::min<size_t>(jpg.size(), INT_MAX));
            if (!stbi_info_from_memory(jpg.data(), size, &w, &h, &n) || w != int(head.W) || h != int(head.H))
                damaged("JPEG header");
            const int nc = head.channels;
            struct StbFree { void operator()(stbi_uc* p) const { stbi_image_free(p); } };
            std::unique_ptr<stbi_uc, StbFree> px(stbi_load_from_memory(jpg.data(), size, &w, &h, &n, nc));
            if (!px || w != int(head.W) || h != int(head.H)) throw std::runtime_error("The packed JPEG file cannot be shown (it can still be unpacked)");
            Sink sink(head, r.x, r.y, r.w, r.h, flags);
            sink.put(0, 0, w, h, px.get(), nc, static_cast<const stbi_uc*>(nullptr), 0);
            sink.finish(out);
            return;
        }
#endif
        copy_out(jpg, out);
        out.flags |= UWU_PIXELS_ARE_JPEG;
        return;
    }
    if (head.kind == FileKind::Animation) {
        const Anim a = read_anim(f);
        int start = frame; // the last frame that does not need the ones before it
        const bool has_a = head.channels == 2 || head.channels == 4;
        while (start > 0) {
            const Frame& k = a.frames[size_t(start)];
            if (k.w == int(head.W) && k.h == int(head.H) && k.op == OP_REPLACE && (!has_a || k.alpha_op == OP_REPLACE)) break;
            --start;
        }
        auto canvas = blank_canvas(head);
        for (int i = start; i <= frame; ++i) apply_frame(head, a.frames[size_t(i)], canvas);
        Sink sink(head, r.x, r.y, r.w, r.h, flags);
        put_canvas(sink, head, canvas);
        sink.finish(out);
        out.frame_index = frame;
        out.duration_ms = a.frames[size_t(frame)].duration;
        return;
    }
    const auto* alph = f.find("ALPH");
    const View img = f.need("IMG ").v;
    Sink sink(head, r.x, r.y, r.w, r.h, flags);
    uint8_t* const direct = alph ? nullptr : sink.direct_rgb(int(head.W), int(head.H));
    if (direct && codec_payload::kind(img.data, img.size) == Kind::LL) {
        codec_ll::decode_to(img.data, img.size, int(head.H), int(head.W), direct);
        sink.finish(out);
        return;
    }
    const Block b = decode_block(head, img, alph ? alph->v : View{}, int(head.W), int(head.H), 0);
    put_block(sink, head, b, 0, 0);
    sink.finish(out);
}

// ---------------------------------------------------------------------------------------------------
// Encoding

struct Settings {
    codec6::EncodeOptions v6;
    codec_ll::EncodeOptions ll;
    double q = 12.0;
    bool lossless = false, fast = false, verify = false;
    int threads = 0;
};

// "name=value,name=value": codec developer switches, so that experiments do not need a new interface.
void apply_advanced(const char* text, Settings& s) {
    auto& o = s.v6;
    const std::string all = text;
    for (size_t pos = 0; pos < all.size();) {
        const size_t end = std::min(all.find(',', pos), all.size());
        const std::string item = all.substr(pos, end - pos);
        pos = end + 1;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) throw std::invalid_argument("advanced: need name=value, got \"" + item + "\"");
        const std::string k = item.substr(0, eq);
        char* stop = nullptr;
        const double v = std::strtod(item.c_str() + eq + 1, &stop);
        if (stop == item.c_str() + eq + 1 || *stop || !(std::fabs(v) < 1e6)) throw std::invalid_argument("advanced: bad value for " + k);
        const int i = int(v);
        const bool b = v != 0;
        if (k == "c444") o.c444 = i;
        else if (k == "conservative") o.conservative = b;
        else if (k == "tools") o.tools = uint16_t(i & codec6::ALL_TOOLS);  // bit mask, see codec6::Tool
        else if (k == "stripes") s.ll.stripes = i;
        else if (k == "match") s.ll.match = i;
        else throw std::invalid_argument("advanced: unknown name \"" + k + "\"");
    }
}

std::vector<uint8_t> encode_ll(const std::vector<uint8_t>& rgb, int W, int H, const Settings& s) {
    auto out = codec_ll::encode(rgb.data(), H, W, s.ll);
    if (s.verify) {
        int h = 0, w = 0;
        if (codec_ll::decode(out.data(), out.size(), h, w, s.threads) != rgb || h != H || w != W)
            throw std::logic_error("Verification failed: lossless data does not decode to the input");
    }
    return out;
}

std::vector<uint8_t> encode_uhb(const uint16_t* px, int W, int H, int nc, int depth, bool fast, const Settings& s) {
    codec_hbd::EncodeOptions o;
    o.fast = fast;
    o.threads = s.threads;
    auto out = codec_hbd::encode(px, H, W, nc, depth, o);
    if (s.verify) {
        codec_hbd::Info f;
        const auto back = codec_hbd::decode(out.data(), out.size(), f, s.threads);
        if (!std::equal(back.begin(), back.end(), px)) throw std::logic_error("Verification failed: lossless data does not decode to the input");
    }
    return out;
}

// One gray plane given as R = G = B. UHB1 wins on photos, the LL codec on drawings and flat areas.
std::vector<uint8_t> encode_gray(const std::vector<uint8_t>& rgb, int W, int H, const Settings& s) {
    std::vector<uint16_t> g(size_t(W) * size_t(H));
    for (size_t i = 0; i < g.size(); ++i) g[i] = rgb[i * 3];
    constexpr int T = 512;
    if (g.size() > size_t(4 * T * T)) { // large: let the middle of the image decide
        const int w = std::min(W, T), h = std::min(H, T);
        std::vector<uint8_t> c3;
        std::vector<uint16_t> c1;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            const size_t i = size_t((H - h) / 2 + y) * size_t(W) + size_t((W - w) / 2 + x);
            c1.push_back(g[i]);
            c3.insert(c3.end(), 3, rgb[i * 3]);
        }
        const size_t a = codec_ll::encode(c3.data(), h, w, s.ll).size(), b = codec_hbd::encode(c1.data(), h, w, 1, 8, {true, 1, 1}).size();
        if (a > b + b / 8 + 64) return encode_uhb(g.data(), W, H, 1, 8, s.fast, s);
        if (b > a + a / 8) return encode_ll(rgb, W, H, s);
    }
    auto a = encode_ll(rgb, W, H, s), b = encode_uhb(g.data(), W, H, 1, 8, s.fast, s);
    return a.size() <= b.size() ? a : b;
}

std::vector<uint8_t> encode_color8(const std::vector<uint8_t>& rgb, int W, int H, bool gray, const Settings& s) {
    if (s.lossless) return gray ? encode_gray(rgb, W, H, s) : encode_ll(rgb, W, H, s);
    auto r = codec6::encode(rgb.data(), H, W, s.q, s.v6);
    if (s.verify) {
        int h = 0, w = 0;
        if (codec6::decode(r.data.data(), r.data.size(), h, w, s.v6.threads) != r.recon_rgb || h != H || w != W)
            throw std::logic_error("Verification failed: lossy data does not decode to the encoder's image");
    }
    return std::move(r.data);
}

// px points at the first sample of a W x H block inside an image with `row` samples per line.
struct Payloads { std::vector<uint8_t> color, alpha; };

Payloads encode_block(const uint8_t* px, size_t row, int W, int H, int nc, const Settings& s) {
    const size_t np = size_t(W) * size_t(H);
    const int cn = nc <= 2 ? 1 : 3;
    std::vector<uint8_t> rgb(np * 3), a;
    bool opaque = true;
    if (nc == 2 || nc == 4) a.resize(np * 3);
    for (int y = 0; y < H; ++y) {
        const uint8_t* p = px + size_t(y) * row;
        uint8_t* d = rgb.data() + size_t(y) * size_t(W) * 3;
        uint8_t* e = a.empty() ? nullptr : a.data() + size_t(y) * size_t(W) * 3;
        for (int x = 0; x < W; ++x, p += nc, d += 3) {
            d[0] = p[0];
            d[1] = p[cn == 3 ? 1 : 0];
            d[2] = p[cn == 3 ? 2 : 0];
            if (e) { e[0] = e[1] = e[2] = p[nc - 1]; e += 3; opaque &= p[nc - 1] == 255; }
        }
    }
    Payloads out;
    out.color = encode_color8(rgb, W, H, cn == 1, s);
    if (!opaque) out.alpha = encode_gray(a, W, H, s);
    return out;
}

Payloads encode_block(const uint16_t* px, size_t row, int W, int H, int nc, int depth, const Settings& s) {
    std::vector<uint16_t> part;
    if (row != size_t(W) * size_t(nc)) {
        part.reserve(size_t(W) * size_t(H) * size_t(nc));
        for (int y = 0; y < H; ++y) part.insert(part.end(), px + size_t(y) * row, px + size_t(y) * row + size_t(W) * size_t(nc));
        px = part.data();
    }
    return {encode_uhb(px, W, H, nc, depth, s.fast, s), {}};
}

std::vector<uint8_t> make_grid(const uwu_encode_params& p, const void* pixels, int depth, Settings s) {
    const int t = p.tile_size, nx = (p.width + t - 1) / t, ny = (p.height + t - 1) / t, n = nx * ny;
    std::vector<Payloads> parts(static_cast<size_t>(n));
    const int workers = worker_count(s.threads, n, 4);
    s.v6.threads = s.ll.threads = s.threads = 1;
    if (s.ll.stripes < 0) s.ll.stripes = 1;
    const size_t row = size_t(p.width) * size_t(p.channels);
    run_jobs(n, workers, [&](int i) {
        const int x = i % nx * t, y = i / nx * t, W = std::min(t, p.width - x), H = std::min(t, p.height - y);
        const size_t at = size_t(y) * row + size_t(x) * size_t(p.channels);
        parts[size_t(i)] = depth == 8
            ? encode_block(static_cast<const uint8_t*>(pixels) + at, row, W, H, p.channels, s)
            : encode_block(static_cast<const uint16_t*>(pixels) + at, row, W, H, p.channels, depth, s);
    });
    std::vector<uint8_t> out;
    put_u32(out, uint32_t(t));
    put_u32(out, uint32_t(t));
    for (const auto& q : parts) {
        put_u32(out, uint32_t(q.color.size()));
        put_u32(out, uint32_t(q.alpha.size()));
    }
    for (const auto& q : parts) {
        out.insert(out.end(), q.color.begin(), q.color.end());
        out.insert(out.end(), q.alpha.begin(), q.alpha.end());
    }
    return out;
}

// Small box-averaged copy of the first frame, transparent parts on white, stored as a lossy image.
std::vector<uint8_t> make_preview(const uwu_encode_params& p, const void* pixels, int depth, double q) {
    const int side = std::max(p.width, p.height);
    const int W = std::max(1, int((int64_t(p.width) * std::min(p.preview, side) + side / 2) / side));
    const int H = std::max(1, int((int64_t(p.height) * std::min(p.preview, side) + side / 2) / side));
    const int nc = p.channels, cn = nc <= 2 ? 1 : 3;
    const bool has_a = nc == 2 || nc == 4;
    const uint64_t maxv = (1u << depth) - 1;
    auto at = [&](size_t i) -> uint64_t {
        return depth == 8 ? static_cast<const uint8_t*>(pixels)[i] : static_cast<const uint16_t*>(pixels)[i];
    };
    std::vector<uint8_t> rgb(size_t(W) * size_t(H) * 3);
    for (int y = 0; y < H; ++y) {
        const int y0 = int(int64_t(p.height) * y / H), y1 = std::max(y0 + 1, int(int64_t(p.height) * (y + 1) / H));
        for (int x = 0; x < W; ++x) {
            const int x0 = int(int64_t(p.width) * x / W), x1 = std::max(x0 + 1, int(int64_t(p.width) * (x + 1) / W));
            double sum[3] = {};
            for (int v = y0; v < y1; ++v) for (int u = x0; u < x1; ++u) {
                const size_t i = (size_t(v) * size_t(p.width) + size_t(u)) * size_t(nc);
                const uint64_t a = has_a ? at(i + size_t(nc) - 1) : maxv;
                for (int c = 0; c < 3; ++c) sum[c] += double(at(i + size_t(cn == 3 ? c : 0)) * a + maxv * (maxv - a));
            }
            const double scale = 255.0 / (double(maxv) * double(maxv) * double(y1 - y0) * double(x1 - x0));
            for (int c = 0; c < 3; ++c) rgb[(size_t(y) * size_t(W) + size_t(x)) * 3 + size_t(c)] = uint8_t(sum[c] * scale + 0.5);
        }
    }
    codec6::EncodeOptions o;
    return codec6::encode(rgb.data(), H, W, std::max(16.0, q), o).data;
}

std::vector<uint8_t> frame_chunk(const Frame& f, const Payloads& d) {
    std::vector<uint8_t> c;
    for (int v : {f.duration, f.x, f.y, f.w, f.h}) put_u32(c, uint32_t(v));
    c.insert(c.end(), {f.op, f.alpha_op, 0, 0, f.key[0], f.key[1], f.key[2], 0});
    put_u32(c, uint32_t(d.color.size()));
    c.insert(c.end(), d.color.begin(), d.color.end());
    c.insert(c.end(), d.alpha.begin(), d.alpha.end());
    return c;
}

void encode_animation(const uwu_encode_params& p, const uint8_t* px, const Settings& s, std::vector<uint8_t>& file) {
    const int W = p.width, H = p.height, nc = p.channels, cn = nc <= 2 ? 1 : 3;
    const size_t np = size_t(W) * size_t(H), fsize = np * size_t(nc);
    std::vector<uint8_t> head;
    put_u32(head, uint32_t(p.loop_count));
    put_u32(head, uint32_t(p.frame_count));
    codec_box::add_chunk(file, "ANIM", head);

    auto emit = [&](const Frame& f, const Payloads& d) { codec_box::add_chunk(file, "FRAM", frame_chunk(f, d)); };
    std::vector<bool> used;
    for (int n = 0; n < p.frame_count; ++n) {
        const uint8_t* cur = px + fsize * size_t(n);
        const uint8_t* old = n ? cur - fsize : nullptr;
        Frame f;
        f.duration = p.durations_ms ? p.durations_ms[n] : 100;
        if (f.duration < 0) throw std::invalid_argument("A frame duration is negative");
        if (n == 0) {
            f.w = W; f.h = H; f.op = OP_REPLACE;
            Payloads d = encode_block(cur, size_t(W) * size_t(nc), W, H, nc, s);
            if (!d.alpha.empty()) f.alpha_op = OP_REPLACE;
            emit(f, d);
            continue;
        }
        // rectangle around everything that changed
        int x0 = W, x1 = -1, y0 = H, y1 = -1;
        const size_t row = size_t(W) * size_t(nc);
        for (int y = 0; y < H; ++y) {
            const uint8_t *a = cur + size_t(y) * row, *b = old + size_t(y) * row;
            if (std::memcmp(a, b, row) == 0) continue;
            y0 = std::min(y0, y);
            y1 = y;
            size_t l = 0, r = row - 1;
            while (a[l] == b[l]) ++l;
            while (a[r] == b[r]) --r;
            x0 = std::min(x0, int(l / size_t(nc)));
            x1 = std::max(x1, int(r / size_t(nc)));
        }
        if (x1 < 0) { emit(f, {}); continue; }
        f.x = x0; f.y = y0; f.w = x1 - x0 + 1; f.h = y1 - y0 + 1;

        const size_t cnt = size_t(f.w) * size_t(f.h);
        std::vector<uint8_t> repl(cnt * 3), add(cnt * 3), key, a_new, a_add;
        bool alpha_changed = false;
        if (nc != cn) { a_new.resize(cnt * 3); a_add.resize(cnt * 3); }
        size_t same = 0;
        used.assign(size_t(1) << 24, false);
        std::vector<bool> changed(cnt);
        for (size_t i = 0; i < cnt; ++i) {
            const size_t at = ((size_t(y0) + i / size_t(f.w)) * size_t(W) + size_t(x0) + i % size_t(f.w)) * size_t(nc);
            const uint8_t *a = cur + at, *b = old + at;
            for (int c = 0; c < 3; ++c) {
                const int k = cn == 3 ? c : 0;
                repl[i * 3 + size_t(c)] = a[k];
                add[i * 3 + size_t(c)] = uint8_t(a[k] - b[k]);
            }
            changed[i] = std::memcmp(a, b, size_t(cn)) != 0;
            if (changed[i]) used[size_t(repl[i * 3]) << 16 | size_t(repl[i * 3 + 1]) << 8 | repl[i * 3 + 2]] = true;
            else ++same;
            if (nc != cn) {
                alpha_changed |= a[nc - 1] != b[nc - 1];
                for (size_t c = 0; c < 3; ++c) { a_new[i * 3 + c] = a[nc - 1]; a_add[i * 3 + c] = uint8_t(a[nc - 1] - b[nc - 1]); }
            }
        }
        // Try the ways to store the rectangle and keep the smallest
        Payloads best;
        best.color = encode_color8(repl, f.w, f.h, cn == 1, s);
        f.op = OP_REPLACE;
        if (same * 8 > cnt || (s.lossless && !s.fast)) {
            auto consider = [&](const std::vector<uint8_t>& rgb, Op op) {
                auto d = cn == 1 ? encode_gray(rgb, f.w, f.h, s) : encode_ll(rgb, f.w, f.h, s);
                if (d.size() < best.color.size()) { best.color = std::move(d); f.op = op; }
            };
            consider(add, OP_ADD);
            size_t k = 0;
            while (k < used.size() && used[k]) ++k; // a colour that no changed pixel has
            if (same && k < used.size()) {
                key = repl;
                const uint8_t kc[3] = {uint8_t(k >> 16), uint8_t(k >> 8), uint8_t(k)};
                for (size_t i = 0; i < cnt; ++i) if (!changed[i]) std::memcpy(&key[i * 3], kc, 3);
                consider(key, OP_KEY);
                if (f.op == OP_KEY) std::memcpy(f.key, kc, 3);
            }
        }
        if (alpha_changed) {
            best.alpha = encode_gray(a_new, f.w, f.h, s);
            f.alpha_op = OP_REPLACE;
            auto d = encode_gray(a_add, f.w, f.h, s);
            if (d.size() < best.alpha.size()) { best.alpha = std::move(d); f.alpha_op = OP_ADD; }
        }
        emit(f, best);
    }
}

void add_metadata(std::vector<uint8_t>& file, const char* name, const uint8_t* data, uint64_t size) {
    if (data && size) codec_box::add_chunk(file, name, data, size_t(size));
}

} // namespace

std::vector<uint8_t> encode(const uwu_encode_params& p, const void* pixels) {
    if (p.struct_size < sizeof(uwu_encode_params)) throw std::invalid_argument("uwu_encode_params.struct_size is not set");
    const int depth = p.bit_depth == 0 ? 8 : p.bit_depth;
    if (!pixels || p.width <= 0 || p.height <= 0 || p.width > 65535 || p.height > 65535) throw std::invalid_argument("Image size out of bounds (1 to 65535)");
    if (p.channels < 1 || p.channels > 4 || depth < 8 || depth > 16) throw std::invalid_argument("Need 1-4 channels of 8-16 bits");
    if (uint64_t(p.width) * uint64_t(p.height) > MAX_PIXELS) throw std::invalid_argument("The image has too many pixels");
    if (depth > 8 && !p.lossless) throw std::invalid_argument("More than 8 bits per sample needs lossless mode");
    if (p.preset < 0 || p.preset > 2) throw std::invalid_argument("Unknown preset");
    if (p.tile_size && (p.tile_size < MIN_TILE || p.tile_size > 65472 || p.tile_size % 64)) throw std::invalid_argument("The tile size must be a multiple of 64");
    if (p.preview && (p.preview < 16 || p.preview > 1024)) throw std::invalid_argument("The preview size must be 16 to 1024");
    const int frames = std::max(1, p.frame_count);
    const bool animated = p.frame_count > 1;
    if (frames > MAX_FRAMES || p.loop_count < 0) throw std::invalid_argument("Bad frame or loop count");
    if (animated && depth > 8) throw std::invalid_argument("Animations hold 8-bit frames only");
    if (animated && p.tile_size) throw std::invalid_argument("Animations cannot be tiled");

    Settings s;
    s.lossless = p.lossless != 0;
    s.fast = p.preset != UWU_PRESET_DEFAULT;
    s.verify = p.verify != 0;
    s.threads = std::clamp(p.threads, 0, 256);
    if (p.q != 0) s.q = p.q;
    if (!(s.q > 0 && s.q <= 1000)) throw std::invalid_argument("q must be above 0 and at most 1000");
    s.v6.fast = p.preset == UWU_PRESET_FAST;
    s.v6.realtime = p.preset == UWU_PRESET_REALTIME;
    s.v6.psnr = p.tune != 0;
    s.v6.recon = s.verify;
    s.v6.threads = s.ll.threads = s.threads;
    s.ll.fast = s.fast;
    if (p.advanced) apply_advanced(p.advanced, s);

    Header h;
    h.kind = animated ? FileKind::Animation : p.tile_size ? FileKind::Tiled : FileKind::Image;
    h.channels = p.channels;
    h.depth = depth;
    h.orientation = p.exif ? codec_box::exif_orientation(p.exif, size_t(p.exif_size)) : 1;
    h.W = uint32_t(p.width);
    h.H = uint32_t(p.height);
    auto file = codec_box::start_file(h);
    if (p.has_cicp) {
        if (p.cicp[3] > 1) throw std::invalid_argument("cicp: full range must be 0 or 1");
        codec_box::add_chunk(file, "cicp", p.cicp, 4);
    }
    add_metadata(file, "mdcv", p.mdcv, 24);
    add_metadata(file, "clli", p.clli, 8);
    if (p.preview) codec_box::add_chunk(file, "prev", make_preview(p, pixels, depth, s.lossless ? 0 : s.q));
    add_metadata(file, "iccp", p.icc, p.icc_size);
    if (animated) {
        encode_animation(p, static_cast<const uint8_t*>(pixels), s, file);
    } else if (p.tile_size) {
        codec_box::add_chunk(file, "TILE", make_grid(p, pixels, depth, s));
    } else {
        const size_t row = size_t(p.width) * size_t(p.channels);
        const Payloads d = depth == 8
            ? encode_block(static_cast<const uint8_t*>(pixels), row, p.width, p.height, p.channels, s)
            : encode_block(static_cast<const uint16_t*>(pixels), row, p.width, p.height, p.channels, depth, s);
        codec_box::add_chunk(file, "IMG ", d.color);
        if (!d.alpha.empty()) codec_box::add_chunk(file, "ALPH", d.alpha);
    }
    add_metadata(file, "exif", p.exif, p.exif_size);
    add_metadata(file, "xmp ", p.xmp, p.xmp_size);
    return file;
}

std::vector<uint8_t> pack_jpeg(const uint8_t* jpg, size_t len) {
    const auto info = codec_box::read_jpeg(jpg, len);
    if (info.W <= 0 || info.H <= 0) throw std::invalid_argument("Not a JPEG file, or a kind that states no image size");
    Header h;
    h.kind = FileKind::Jpeg;
    h.channels = info.components == 1 ? 1 : 3;
    h.orientation = codec_box::exif_orientation(info.exif.data(), info.exif.size());
    h.W = uint32_t(info.W);
    h.H = uint32_t(info.H);
    auto file = codec_box::start_file(h);
    codec_box::add_chunk(file, "JPEG", codec_jpeg_ll::encode(jpg, len)); // metadata stays inside the JPEG
    return file;
}

std::vector<uint8_t> unpack_jpeg(const uint8_t* blob, size_t len) {
    return restore_jpeg(codec_box::parse(blob, len));
}

void info(const uint8_t* blob, size_t len, uwu_image& out) {
    clear(out);
    fill_info(codec_box::parse(blob, len, false), out);
}

void decode(const uint8_t* blob, size_t len, int frame, uint64_t max_pixels, uint32_t flags, uwu_image& out) {
    clear(out);
    render(codec_box::parse(blob, len), len, frame, nullptr, max_pixels, flags, out);
}

int parts(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t flags, uwu_image& out) {
    clear(out);
    const File f = codec_box::parse(blob, len);
    fill_info(f, out);
    const Header& h = f.head;
    if (h.kind != FileKind::Image || h.depth != 8 || h.channels != 3) return 1;
    check_size(uint64_t(h.W) * h.H, len, max_pixels, flags);
    const View v = f.need("IMG ").v;
    check_dims(v, int(h.W), int(h.H));
    return codec_payload::kind(v.data, v.size) == Kind::LL ? codec_ll::stripes(v.data, v.size) : 1;
}

void decode_part(const uint8_t* blob, size_t len, int part, uint32_t flags, uwu_image& out, int& y) {
    clear(out);
    const File f = codec_box::parse(blob, len, false); // parts() has checked it
    const View v = f.need("IMG ").v;
    if (f.head.kind != FileKind::Image || f.head.depth != 8 || f.head.channels != 3 || codec_payload::kind(v.data, v.size) != Kind::LL)
        throw std::invalid_argument("This file has no parts");
    fill_info(f, out);
    int rows = 0, w = 0;
    const auto rgb = codec_ll::decode_stripe(v.data, v.size, part, y, rows, w);
    Sink sink(f.head, 0, 0, w, rows, flags);
    sink.put(0, 0, w, rows, rgb.data(), 3, static_cast<const uint8_t*>(nullptr), 0);
    sink.finish(out);
}

void decode_region(const uint8_t* blob, size_t len, int x, int y, int w, int h, uint64_t max_pixels,
                   uint32_t flags, uwu_image& out) {
    clear(out);
    const Rect r{x, y, w, h};
    render(codec_box::parse(blob, len), len, 0, &r, max_pixels, flags & ~uint32_t(UWU_DECODE_JPEG_BYTES), out);
}

void decode_preview(const uint8_t* blob, size_t len, uint32_t flags, uwu_image& out) {
    clear(out);
    Header head;
    const View v = codec_box::find_preview(blob, len, head);
    if (!v.data) throw std::runtime_error("The file has no preview");
    uint32_t w = 0, h = 0;
    if (!codec_payload::dims(v.data, v.size, w, h) || w == 0 || h == 0 || w > 1024 || h > 1024) damaged("preview");
    out.full_width = int(head.W);
    out.full_height = int(head.H);
    out.frame_count = 1;
    out.orientation = head.orientation;
    out.payload = int(codec_payload::kind(v.data, v.size));
    head.channels = 3;
    head.depth = 8;
    const Block b = decode_block(head, v, {}, int(w), int(h), 0);
    Sink sink(head, 0, 0, int(w), int(h), flags);
    put_block(sink, head, b, 0, 0);
    sink.finish(out);
}

struct Player::Impl {
    std::vector<uint8_t> blob;
    File file;
    Anim anim;
    std::vector<uint8_t> canvas;
    uint64_t max_pixels = 0;
    uint32_t flags = 0;
    size_t next = 0;
};

Player::Player(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t flags) : p_(std::make_unique<Impl>()) {
    if (!blob) throw std::invalid_argument("No data");
    p_->blob.assign(blob, blob + len);
    p_->file = codec_box::parse(p_->blob.data(), len);
    p_->max_pixels = max_pixels;
    p_->flags = flags;
    const Header& h = p_->file.head;
    if (h.kind != FileKind::Animation) return;
    check_size(uint64_t(h.W) * h.H, len, max_pixels, flags);
    p_->anim = read_anim(p_->file);
    p_->canvas = blank_canvas(h);
}

Player::~Player() = default;

void Player::info(uwu_image& out) const {
    clear(out);
    fill_info(p_->file, out);
}

bool Player::next(uwu_image& out) {
    clear(out);
    Impl& s = *p_;
    if (s.file.head.kind != FileKind::Animation) {
        if (s.next++) return false;
        render(s.file, s.blob.size(), 0, nullptr, s.max_pixels, s.flags, out);
        return true;
    }
    if (s.next >= s.anim.frames.size()) return false;
    const Header& h = s.file.head;
    fill_info(s.file, out);
    apply_frame(h, s.anim.frames[s.next], s.canvas);
    Sink sink(h, 0, 0, int(h.W), int(h.H), s.flags);
    put_canvas(sink, h, s.canvas);
    sink.finish(out);
    out.frame_index = int(s.next);
    out.duration_ms = s.anim.frames[s.next].duration;
    ++s.next;
    return true;
}

} // namespace codec_any
