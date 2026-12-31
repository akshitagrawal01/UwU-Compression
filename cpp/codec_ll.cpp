// Entry points of the lossless codec: header, choice of the model, stripes and threads.
// The models are in codec_ll_photo.cpp, codec_ll_match.cpp and codec_ll_screen.cpp.
#include "codec_ll.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>

#include "codec_ll_colour.hpp"
#include "codec_ll_match.hpp"
#include "codec_ll_photo.hpp"
#include "codec_ll_screen.hpp"
#include "codec_thread.hpp"

namespace codec_ll {
namespace {

// Header: magic, mode, stripes, colour transform, flags, H, W, then the length of every stripe but the last
// (sizes and lengths are u32 LE).
constexpr uint8_t MAGIC[4] = {'L', 'L', 'F', '7'};
constexpr size_t HEADER = 16;
constexpr uint8_t MODE_PHOTO = 0, MODE_MATCH = 1, MODE_SCREEN = 2;
constexpr uint8_t FLAG_MEMORY = 1; // photo::Mode::memory
constexpr int MAX_STRIPES = 64;
constexpr int GROUP = 16;          // stripes start at a multiple of this many rows

using Bytes = std::vector<uint8_t>;

struct Result {
    uint8_t mode = 0, flags = 0;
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

int group_count(int H) { return (H + GROUP - 1) / GROUP; }
int stripe_row(int H, int n, int k) { return std::min(H, GROUP * int(int64_t(group_count(H)) * k / n)); }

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

// Screenshots and drawings: many samples equal the one two pixels to the right, and flat areas end in hard edges.
// Smooth photos can have the first, but hardly ever the second.
bool looks_like_screen(const uint8_t* rgb, int H, int W) {
    constexpr int RUN = 8, JUMP = 16;
    size_t hits = 0, pairs = 0, edges = 0, all = 0;
    for (int y = 0; y < H; y += 4) {
        const uint8_t* row = rgb + size_t(y) * size_t(W) * 3;
        for (int x = 0; x + 2 < W; x += 2, ++pairs) hits += std::memcmp(row + size_t(x) * 3, row + size_t(x + 2) * 3, 3) == 0;
        for (int x = 1, run = 1; x < W; ++x, ++all) {
            const uint8_t* p = row + size_t(x) * 3;
            const int d = std::max({std::abs(p[0] - p[-3]), std::abs(p[1] - p[-2]), std::abs(p[2] - p[-1])});
            edges += run >= RUN && d >= JUMP;
            run = d ? 1 : run + 1;
        }
    }
    return hits * 20 > pairs * 7 && edges * 5000 > all;
}

// Smooth integer approximation of 64 * log2(m + 1).
int log_cost(int m) {
    const int v = m + 1, e = 31 - __builtin_clz(unsigned(v));
    return 64 * e + (((v - (1 << e)) * 64) >> e);
}

// How well a colour transform suits the image: sum over some rows of the cost of simple prediction errors.
uint64_t rct_cost(const uint8_t* rgb, int H, int W, int rct) {
    std::vector<int16_t> row[2];
    row[0].resize(size_t(W) * 3);
    row[1].resize(size_t(W) * 3);
    uint64_t sum = 0;
    for (int y = std::min(8, H - 1); y < H; y += 16) {
        for (int k = 0; k < 2; ++k) {
            const uint8_t* q = rgb + size_t(std::max(0, y - 1 + k)) * size_t(W) * 3;
            for (int x = 0; x < W; ++x) fwd_rct(rct, q[3 * x], q[3 * x + 1], q[3 * x + 2], row[k].data() + size_t(x) * 3);
        }
        const int16_t *a = row[0].data(), *b = row[1].data();
        for (int i = 3; i < 3 * W; ++i) {
            const int n = a[i], w = b[i - 3], hi = std::max(n, w), lo = std::min(n, w);
            sum += uint64_t(log_cost(std::abs(b[i] - std::max(lo, std::min(hi, n + w - a[i - 3])))));
        }
    }
    return sum;
}

// Share (0..1000) of colours that a JPEG decoder can produce.
int jpeg_share(const uint8_t* rgb, int H, int W) {
    int64_t hits = 0, all = 0;
    for (int y = std::min(8, H - 1); y < H; y += 16) {
        const uint8_t* q = rgb + size_t(y) * size_t(W) * 3;
        int16_t c[3] = {128, 0, 0};
        for (int x = 0; x < W; x += 3, ++all) {
            const int16_t p[3] = {c[0], c[1], c[2]};
            hits += rgb_to_jpeg(q[3 * x], q[3 * x + 1], q[3 * x + 2], p, c);
        }
    }
    return int(1000 * hits / all);
}

// Finds the colour transform, and whether remembered colours pay off.
photo::Mode choose_mode(const uint8_t* rgb, int H, int W, const EncodeOptions& opt) {
    constexpr int CAND[] = {1, 3, 0, 7}, NC = 4;
    const int share = jpeg_share(rgb, H, W);
    photo::Mode m{RCT_JPEG, false};
    if (share >= 990) return m;
    uint64_t cost[NC]{};
    parallel(NC, opt.threads, [&](int i) { cost[i] = rct_cost(rgb, H, W, CAND[i]); });
    m.rct = CAND[std::min_element(cost, cost + NC) - cost];

    // Try the remaining choices on a few bands of the image.
    constexpr int BANDS = 3, ROWS = 2 * GROUP, NT = 3;
    const int nb = H > 4 * BANDS * ROWS ? BANDS : 1, rows = nb == 1 ? std::min(H, BANDS * ROWS) : ROWS;
    const photo::Mode tries[NT] = {{m.rct, false}, {m.rct, true}, {RCT_JPEG, false}};
    const bool wanted[NT] = {true, !opt.fast, share >= 900};
    if (!wanted[1] && !wanted[2]) return m;
    size_t size[NT * BANDS]{};
    parallel(NT * nb, opt.threads, [&](int i) {
        if (!wanted[i / nb]) return;
        const int y0 = int(int64_t(H - rows) * (2 * (i % nb) + 1) / (2 * nb));
        size[i] = photo::enc_stripe(rgb, W, y0, y0 + rows, tries[i / nb]).size();
    });
    size_t best = SIZE_MAX;
    for (int t = 0; t < NT; ++t) {
        size_t sum = 0;
        for (int b = 0; b < nb; ++b) sum += size[t * nb + b];
        if (t == 1) sum += sum / 256; // decoding is slower with remembered colours
        if (wanted[t] && sum < best) { best = sum; m = tries[t]; }
    }
    return m;
}

int stripe_count(int H, int W, int64_t pixels, int wanted) {
    const int64_t n = wanted > 0 ? wanted : int64_t(H) * W / pixels;
    return int(std::max<int64_t>(1, std::min<int64_t>({n, group_count(H), MAX_STRIPES})));
}

template <typename F>
Result encode_stripes(int H, int n, int threads, uint8_t mode, const photo::Mode& m, F&& f) {
    Result r;
    r.mode = mode;
    r.flags = mode == MODE_PHOTO && m.memory ? FLAG_MEMORY : 0;
    r.rct = m.rct;
    r.bodies.resize(size_t(n));
    parallel(n, threads, [&](int k) { r.bodies[size_t(k)] = f(stripe_row(H, n, k), stripe_row(H, n, k + 1)); });
    return r;
}
Result encode_photo(const uint8_t* rgb, int H, int W, const photo::Mode& m, const EncodeOptions& opt) {
    return encode_stripes(H, stripe_count(H, W, 1 << 19, opt.stripes), opt.threads, MODE_PHOTO, m,
                          [&](int y0, int y1) { return photo::enc_stripe(rgb, W, y0, y1, m); });
}
Result encode_match(const uint8_t* rgb, int H, int W, int rct, const EncodeOptions& opt) {
    return encode_stripes(H, stripe_count(H, W, 1 << 20, opt.stripes), opt.threads, MODE_MATCH, {rct, false},
                          [&](int y0, int y1) { return match::enc_stripe(rgb, W, y0, y1, rct); });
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
    if (px <= 4096) { // tiny: try everything
        for (const int rct : {1, 3, 0, 7, RCT_JPEG})
            for (const bool memory : {false, true}) offer(encode_photo(rgb, H, W, {rct, memory}, opt));
        if (screen) offer(encode_match(rgb, H, W, 1, opt));
    } else if (best.bodies.empty() || best.size() * 32 > px) { // else a drawing that the other models never win
        const photo::Mode m = choose_mode(rgb, H, W, opt);
        if (screen && px <= match::MAX_PIXELS) offer(encode_match(rgb, H, W, m.rct == RCT_JPEG ? 1 : m.rct, opt));
        offer(encode_photo(rgb, H, W, m, opt));
    }

    Bytes out;
    out.reserve(best.size());
    out.insert(out.end(), MAGIC, MAGIC + 4);
    out.push_back(best.mode);
    out.push_back(uint8_t(best.bodies.size()));
    out.push_back(uint8_t(best.rct));
    out.push_back(best.flags);
    write_u32(out, uint32_t(H));
    write_u32(out, uint32_t(W));
    for (size_t k = 0; k + 1 < best.bodies.size(); ++k) write_u32(out, uint32_t(best.bodies[k].size()));
    for (const Bytes& b : best.bodies) out.insert(out.end(), b.begin(), b.end());
    return out;
}

namespace {

struct Layout {
    uint8_t mode = 0;
    int n = 1, H = 0, W = 0;
    photo::Mode m;
    std::vector<size_t> pos; // stripe k is at pos[k] .. pos[k + 1]
};

// Checks the header and finds the stripes.
Layout read_layout(const uint8_t* blob, size_t len) {
    if (!blob) throw std::invalid_argument("blob must not be null");
    if (len < HEADER || std::memcmp(blob, MAGIC, 4) != 0)
        throw std::invalid_argument("Not a lossless stream of this version");
    const uint8_t mode = blob[4];
    const int n = blob[5], rct = blob[6], flags = blob[7];
    const uint32_t H32 = read_u32(blob + 8), W32 = read_u32(blob + 12);
    if (mode > MODE_SCREEN || n < 1 || n > MAX_STRIPES || rct >= NUM_RCT ||
        flags > (mode == MODE_PHOTO ? FLAG_MEMORY : 0))
        throw std::invalid_argument("Unsupported lossless header fields");
    if (H32 < 1 || W32 < 1 || H32 > MAX_DIM || W32 > MAX_DIM || uint64_t(H32) * W32 > MAX_PIXELS)
        throw std::invalid_argument("Invalid lossless dimensions");
    const uint64_t px = uint64_t(H32) * W32;
    if (n > group_count(int(H32)) || (mode == MODE_SCREEN && (n != 1 || rct != 0)) ||
        (mode == MODE_MATCH && (px > match::MAX_PIXELS || rct == RCT_JPEG)))
        throw std::invalid_argument("Unsupported lossless header fields");
    const size_t start = HEADER + 4 * size_t(n - 1);
    if (len < start) throw std::invalid_argument("Truncated lossless stream");
    Layout l{mode, n, int(H32), int(W32), {rct, (flags & FLAG_MEMORY) != 0}, std::vector<size_t>(size_t(n) + 1)};
    l.pos[0] = start;
    for (size_t k = 0; k + 1 < size_t(n); ++k) {
        const size_t sz = read_u32(blob + HEADER + 4 * k);
        if (sz > len - l.pos[k]) throw std::invalid_argument("Truncated lossless stream");
        l.pos[k + 1] = l.pos[k] + sz;
    }
    l.pos[size_t(n)] = len;
    // Every pixel of the other two models costs more than 1/1024 byte.
    if (mode != MODE_SCREEN && px > 65536 && uint64_t(len - start) * 1024 < px) throw std::invalid_argument("Damaged lossless stream: too small");
    return l;
}

// rgb: the first row of the stripe
bool decode_one(const uint8_t* blob, const Layout& l, int k, uint8_t* rgb) {
    const uint8_t* const p = blob + l.pos[size_t(k)];
    const size_t size = l.pos[size_t(k) + 1] - l.pos[size_t(k)];
    const int rows = stripe_row(l.H, l.n, k + 1) - stripe_row(l.H, l.n, k);
    return l.mode == MODE_MATCH ? match::dec_stripe(p, size, rgb, l.W, 0, rows, l.m.rct) : photo::dec_stripe(p, size, rgb, l.W, 0, rows, l.m);
}

void decode_all(const uint8_t* blob, size_t len, const Layout& l, uint8_t* rgb, int threads) {
    std::atomic<bool> ok{true};
    if (l.mode == MODE_SCREEN) {
        Bytes b;
        ok = screen::decode(blob + l.pos[0], len - l.pos[0], l.H, l.W, b) == 0 && b.size() == size_t(l.H) * size_t(l.W) * 3;
        if (ok) std::memcpy(rgb, b.data(), b.size());
    } else {
        parallel(l.n, threads, [&](int k) {
            if (!decode_one(blob, l, k, rgb + size_t(stripe_row(l.H, l.n, k)) * size_t(l.W) * 3)) ok = false;
        });
    }
    if (!ok) throw std::invalid_argument("Damaged lossless stream");
}

} // namespace

std::vector<uint8_t> decode(const uint8_t* blob, size_t len, int& out_H, int& out_W, int threads) {
    const Layout l = read_layout(blob, len);
    Bytes rgb(size_t(l.H) * size_t(l.W) * 3);
    decode_all(blob, len, l, rgb.data(), threads);
    out_H = l.H;
    out_W = l.W;
    return rgb;
}

void decode_to(const uint8_t* blob, size_t len, int H, int W, uint8_t* rgb, int threads) {
    const Layout l = read_layout(blob, len);
    if (l.H != H || l.W != W) throw std::invalid_argument("Unexpected lossless dimensions");
    decode_all(blob, len, l, rgb, threads);
}

int stripes(const uint8_t* blob, size_t len) {
    const Layout l = read_layout(blob, len);
    return l.mode == MODE_SCREEN ? 1 : l.n;
}

std::vector<uint8_t> decode_stripe(const uint8_t* blob, size_t len, int k, int& y0, int& rows, int& out_W) {
    const Layout l = read_layout(blob, len);
    if (l.mode == MODE_SCREEN || k < 0 || k >= l.n) throw std::invalid_argument("No such stripe");
    y0 = stripe_row(l.H, l.n, k);
    rows = stripe_row(l.H, l.n, k + 1) - y0;
    out_W = l.W;
    Bytes rgb(size_t(rows) * size_t(l.W) * 3);
    if (!decode_one(blob, l, k, rgb.data())) throw std::invalid_argument("Damaged lossless stream");
    return rgb;
}

} // namespace codec_ll
