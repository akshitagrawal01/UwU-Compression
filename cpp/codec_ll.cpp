// Entry points of the lossless codec: header, choice of the model, stripes and threads.
// The models are in codec_ll_photo.cpp and codec_ll_screen.cpp.
#include "codec_ll.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>

#include "codec_ll_photo.hpp"
#include "codec_ll_screen.hpp"
#include "codec_thread.hpp"

namespace codec_ll {
namespace {

// Header: magic, mode, stripes, colour transform, 0, H, W, then the length of every stripe but the last
// (sizes and lengths are u32 LE).
constexpr uint8_t MAGIC[4] = {'L', 'L', 'F', '6'};
constexpr size_t HEADER = 16;
constexpr uint8_t MODE_SCREEN = 3; // 0..2 are photo::Kind
constexpr int MAX_STRIPES = 64;

using Bytes = std::vector<uint8_t>;
using photo::Kind;

struct Result {
    uint8_t mode = 0;
    int rct = 0;
    std::vector<Bytes> bodies;

    size_t size() const {
        size_t s = HEADER + 4 * (bodies.size() - 1);
        for (const Bytes& b : bodies) s += b.size();
        return s;
    }
};

uint32_t read_u32(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
void write_u32(Bytes& o, uint32_t v) {
    for (int k = 0; k < 4; ++k) o.push_back(uint8_t(v >> (8 * k)));
}

int stripe_row(int H, int n, int k) { return int(int64_t(H) * k / n); }

// Runs fn(0..n-1) on up to `threads` threads (0 = one per CPU). The first exception is passed on.
template <typename F>
void parallel(int n, int threads, F&& fn) {
    if (threads < 1) threads = std::max(1, int(codec_rt::thread::hardware_concurrency()));
    const int nw = std::min({n, 16, threads});
    std::atomic<int> next{0};
    std::exception_ptr err;
    std::mutex mx;
    auto work = [&] {
        try {
            for (int k; (k = next.fetch_add(1, std::memory_order_relaxed)) < n;) fn(k);
        } catch (...) {
            const std::lock_guard<std::mutex> lock(mx);
            if (!err) err = std::current_exception();
        }
    };
    std::vector<codec_rt::thread> pool;
    pool.reserve(size_t(nw - 1));
    try {
        for (int t = 1; t < nw; ++t) pool.emplace_back(work);
    } catch (...) {
        // no more threads: this one does the rest
    }
    work();
    for (auto& t : pool) t.join();
    if (err) std::rethrow_exception(err);
}

// Many samples equal to the one two pixels to the right: probably not a photo.
bool looks_like_screen(const uint8_t* rgb, int H, int W) {
    size_t hits = 0, all = 0;
    for (int y = 0; y < H; y += 4) {
        const uint8_t* row = rgb + size_t(y) * size_t(W) * 3;
        for (int x = 0; x + 2 < W; x += 2, ++all) hits += std::memcmp(row + size_t(x) * 3, row + size_t(x + 2) * 3, 3) == 0;
    }
    return hits * 20 > all * 7;
}

struct Trial { int rct; uint64_t bytes; }; // bytes: estimate for the whole image

// Finds the colour transform with the smallest result on a few bands of the image.
Trial try_rcts(const uint8_t* rgb, int H, int W, int threads) {
    constexpr int CAND[] = {1, 3, 0, 7}, NC = 4, BANDS = 4, ROWS = 32;
    const int nb = H > 2 * BANDS * ROWS ? BANDS : 1;
    const int rows = nb == 1 ? std::min(H, BANDS * ROWS) : ROWS;
    size_t size[NC * BANDS]{};
    parallel(NC * nb, threads, [&](int i) {
        const int y0 = int(int64_t(H - rows) * (2 * (i % nb) + 1) / (2 * nb));
        size[i] = photo::enc_stripe(rgb, W, y0, y0 + rows, {Kind::Fast, CAND[i / nb]}).size();
    });
    Trial t{0, UINT64_MAX};
    for (int c = 0; c < NC; ++c) {
        uint64_t s = 0;
        for (int b = 0; b < nb; ++b) s += size[c * nb + b];
        s = s * uint64_t(H) / uint64_t(rows * nb);
        if (s < t.bytes) t = {CAND[c], s};
    }
    return t;
}

int stripe_count(int H, int W, Kind kind, int wanted) {
    const int64_t px = int64_t(H) * W;
    const int64_t n = wanted > 0 ? wanted : px / (kind == Kind::Match ? 1 << 20 : 3 << 17);
    return int(std::max<int64_t>(1, std::min<int64_t>({n, H, MAX_STRIPES})));
}

Result encode_photo(const uint8_t* rgb, int H, int W, Kind kind, int rct, const EncodeOptions& opt) {
    Result r;
    r.mode = uint8_t(kind);
    r.rct = rct;
    const int n = stripe_count(H, W, kind, opt.stripes);
    r.bodies.resize(size_t(n));
    parallel(n, opt.threads, [&](int k) {
        r.bodies[size_t(k)] = photo::enc_stripe(rgb, W, stripe_row(H, n, k), stripe_row(H, n, k + 1), {kind, rct});
    });
    return r;
}

} // namespace

std::vector<uint8_t> encode(const uint8_t* rgb, int H, int W, const EncodeOptions& opt) {
    if (!rgb) throw std::invalid_argument("rgb must not be null");
    if (H < 1 || W < 1 || uint32_t(H) > MAX_DIM || uint32_t(W) > MAX_DIM || uint64_t(H) * uint64_t(W) > MAX_PIXELS)
        throw std::invalid_argument("Invalid image dimensions");
    const uint64_t px = uint64_t(H) * uint64_t(W);

    Result best;
    auto offer = [&](Result r) {
        if (best.bodies.empty() || r.size() < best.size()) best = std::move(r);
    };
    auto offer_screen = [&](Bytes b) {
        if (!b.empty()) {
            Result r;
            r.mode = MODE_SCREEN;
            r.bodies.push_back(std::move(b));
            offer(std::move(r));
        }
    };

    const bool screen = opt.match < 0 ? looks_like_screen(rgb, H, W) : opt.match > 0;
    offer_screen(screen::encode_palette(rgb, H, W));
    if (screen) offer_screen(screen::encode_true_colour(rgb, H, W));
    const Trial t = try_rcts(rgb, H, W, opt.threads);
    if (best.bodies.empty() || best.size() * 2 > t.bytes) {
        // For screenshots and tiny images the default tries everything the fast mode does.
        const bool match = screen && px <= photo::MAX_MATCH_PIXELS;
        if (opt.fast || match || px <= 65536) offer(encode_photo(rgb, H, W, match ? Kind::Match : Kind::Fast, t.rct, opt));
        if (!opt.fast) offer(encode_photo(rgb, H, W, Kind::Full, t.rct, opt));
    }

    Bytes out;
    out.reserve(best.size());
    out.insert(out.end(), MAGIC, MAGIC + 4);
    out.push_back(best.mode);
    out.push_back(uint8_t(best.bodies.size()));
    out.push_back(uint8_t(best.rct));
    out.push_back(0);
    write_u32(out, uint32_t(H));
    write_u32(out, uint32_t(W));
    for (size_t k = 0; k + 1 < best.bodies.size(); ++k) write_u32(out, uint32_t(best.bodies[k].size()));
    for (const Bytes& b : best.bodies) out.insert(out.end(), b.begin(), b.end());
    return out;
}

std::vector<uint8_t> decode(const uint8_t* blob, size_t len, int& out_H, int& out_W, int threads) {
    if (!blob) throw std::invalid_argument("blob must not be null");
    if (len < HEADER || std::memcmp(blob, MAGIC, 4) != 0)
        throw std::invalid_argument("Not a lossless stream of this version");
    const uint8_t mode = blob[4];
    const int n = blob[5], rct = blob[6];
    const uint32_t H32 = read_u32(blob + 8), W32 = read_u32(blob + 12);
    if (mode > MODE_SCREEN || n < 1 || n > MAX_STRIPES || rct >= photo::NUM_RCT || blob[7] != 0)
        throw std::invalid_argument("Unsupported lossless header fields");
    if (H32 < 1 || W32 < 1 || H32 > MAX_DIM || W32 > MAX_DIM || uint64_t(H32) * W32 > MAX_PIXELS)
        throw std::invalid_argument("Invalid lossless dimensions");
    const uint64_t px = uint64_t(H32) * W32;
    if (uint32_t(n) > H32 || (mode == MODE_SCREEN && (n != 1 || rct != 0)) ||
        (mode == uint8_t(Kind::Match) && px > photo::MAX_MATCH_PIXELS))
        throw std::invalid_argument("Unsupported lossless header fields");
    const size_t start = HEADER + 4 * size_t(n - 1);
    if (len < start) throw std::invalid_argument("Truncated lossless stream");
    std::vector<size_t> pos(size_t(n) + 1);
    pos[0] = start;
    for (size_t k = 0; k + 1 < size_t(n); ++k) {
        const size_t sz = read_u32(blob + HEADER + 4 * k);
        if (sz > len - pos[k]) throw std::invalid_argument("Truncated lossless stream");
        pos[k + 1] = pos[k] + sz;
    }
    pos[size_t(n)] = len;
    // Every pixel of the photo model costs more than 1/1024 byte.
    if (mode != MODE_SCREEN && px > 65536 && uint64_t(len - start) * 1024 < px) throw std::invalid_argument("Damaged lossless stream: too small");

    const int H = int(H32), W = int(W32);
    Bytes rgb;
    bool ok = true;
    if (mode == MODE_SCREEN) {
        ok = screen::decode(blob + start, len - start, H, W, rgb) == 0;
    } else {
        rgb.resize(size_t(px) * 3);
        std::atomic<bool> good{true};
        parallel(n, threads, [&](int k) {
            const size_t i = size_t(k);
            if (!photo::dec_stripe(blob + pos[i], pos[i + 1] - pos[i], rgb.data(), W, stripe_row(H, n, k), stripe_row(H, n, k + 1), {Kind(mode), rct}))
                good = false;
        });
        ok = good;
    }
    if (!ok) throw std::invalid_argument("Damaged lossless stream");
    out_H = H;
    out_W = W;
    return rgb;
}

} // namespace codec_ll
