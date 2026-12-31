#pragma once
// Coder for the quantized DCT blocks of a JPEG file. One template does both directions, so the encoder and the decoder
// cannot drift apart. Integer arithmetic only: every platform makes the same bytes.
//
// Every size is one symbol of 16. Its probabilities are the mean of up to four adaptive tables, picked by an estimate of
// the size from the blocks around it and the coefficients before it. No table depends on the symbol coded just before, so
// the processor can work on several coefficients at once.
#include "codec_jpeg_model.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#define CODEC_JPEG_INLINE __forceinline
#else
#define CODEC_JPEG_INLINE inline __attribute__((always_inline)) // the coder state has to stay in registers
#endif

namespace codec_jpeg_ctx {

constexpr uint8_t ZIGZAG[64] = {0,  1,  8,  16, 9,  2,  3,  10, 17, 24, 32, 25, 18, 11, 4,  5,  12, 19, 26, 33, 40, 48,
                                41, 34, 27, 20, 13, 6,  7,  14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
                                30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};

// cos((2x+1)u*pi/16) * c(u) / 2, scaled by 8192.
constexpr int BASIS[8][8] = {
    {2896, 2896, 2896, 2896, 2896, 2896, 2896, 2896},     {4017, 3406, 2276, 799, -799, -2276, -3406, -4017},
    {3784, 1567, -1567, -3784, -3784, -1567, 1567, 3784}, {3406, -799, -4017, -2276, 2276, 4017, 799, -3406},
    {2896, -2896, -2896, 2896, 2896, -2896, -2896, 2896}, {2276, -4017, 799, 3406, -3406, -799, 4017, -2276},
    {1567, -3784, 3784, -1567, -1567, 3784, -3784, 1567}, {799, -2276, 3406, -4017, 4017, -3406, 2276, -799}};

// ---------------------------------------------------------------- range coder, 64 bits, whole bytes
inline uint64_t big_endian(uint64_t v) {
    if constexpr (std::endian::native == std::endian::big) return v;
#if defined(_MSC_VER) && !defined(__clang__)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}
inline uint64_t load_be(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return big_endian(v);
}
inline void store_be(uint8_t* p, uint64_t v) {
    v = big_endian(v);
    std::memcpy(p, &v, 8);
}

// The range has 16 bits and is shifted up after each symbol, so that eight or sixteen limits fit one vector and nothing is divided.
// Bits that cannot be predicted go to a second stream, which starts at the end of the data and runs backwards.
struct Encoder {
    static constexpr bool ENC = true;
    uint64_t low = 0; // its first `shift` bits belong to a byte that is already begun
    uint32_t range = 65535;
    int shift = 0, raw_shift = 0;
    uint64_t raw_bits = 0;
    size_t n = 0, raw_n = 0;
    std::vector<uint8_t> out, plain;
    explicit Encoder(size_t expected) { out.resize(expected + 4096); plain.resize(expected / 4 + 4096); }
    void room(size_t k) {
        if (out.size() < n + k) out.resize(out.size() * 3 / 2 + k);
        if (plain.size() < raw_n + k) plain.resize(plain.size() * 3 / 2 + k);
    }
    void carry() { for (size_t i = n; i-- > 0 && ++out[i] == 0;) {} }
    CODEC_JPEG_INLINE void put(uint32_t from, uint32_t size) {
        const uint64_t add = uint64_t(from) << (48 - shift);
        low += add;
        if (low < add) [[unlikely]] carry();
        store_be(out.data() + n, low);
        const int d = std::countl_zero(size) - 16;
        range = size << d;
        shift += d;
        n += size_t(shift >> 3);
        low <<= shift & 24;
        shift &= 7;
    }
    CODEC_JPEG_INLINE int bit(uint32_t p1, int b) { // p1: probability of a 1, of 65536
        const uint32_t r = range * p1 >> 16, zero = uint32_t(b) - 1; // all ones if b = 0
        put(r & zero, r + ((range - 2 * r) & zero));
        return b;
    }
    CODEC_JPEG_INLINE uint32_t raw(uint32_t v, int bits) { // bits <= 24
        raw_bits |= uint64_t(v) << raw_shift;
        for (int i = 0; i < 4; ++i) plain[raw_n + size_t(i)] = uint8_t(raw_bits >> 8 * i);
        raw_shift += bits;
        raw_n += size_t(raw_shift >> 3);
        raw_bits >>= raw_shift & 56;
        raw_shift &= 7;
        return v;
    }
    void finish() {
        room(8);
        store_be(out.data() + n, low);
        plain[raw_n] = uint8_t(raw_bits);
        out.resize(n + 3);
        out.insert(out.end(), plain.rend() - ptrdiff_t(raw_n + (raw_shift > 0)), plain.rend());
    }
};

struct Decoder {
    static constexpr bool ENC = false;
    static constexpr size_t PAD = 4096; // zeros on both sides: one block never reads further than room() looks ahead
    std::vector<uint8_t> data;
    const uint8_t *p, *end, *raw_p, *begin;
    uint64_t value;
    uint32_t range = 65535;
    int valid = 56, raw_shift = 0; // bits in value that come from before p
    Decoder(const uint8_t* d, size_t n) {
        data.resize(n + 2 * PAD);
        begin = data.data() + PAD;
        std::copy(d, d + n, data.begin() + ptrdiff_t(PAD));
        end = raw_p = begin + n;
        value = load_be(begin);
        p = begin + 7;
    }
    void room(size_t) const { if (p > end + 16 || raw_p < begin) throw std::runtime_error("LLJ4: the data ends too early"); }
    CODEC_JPEG_INLINE uint32_t at() const { return uint32_t(value >> 48); }
    CODEC_JPEG_INLINE void take(uint32_t from, uint32_t size) {
        const int d = std::countl_zero(size) - 16;
        range = size << d;
        valid -= d;
        value = (value - (uint64_t(from) << 48)) << d | load_be(p) >> (valid & 63);
        p += (63 - valid) >> 3;
        valid |= 56;
    }
    CODEC_JPEG_INLINE int bit(uint32_t p1, int) {
        const uint32_t r = range * p1 >> 16;
        const int b = at() < r;
        const uint32_t zero = uint32_t(b) - 1;
        take(r & zero, r + ((range - 2 * r) & zero));
        return b;
    }
    CODEC_JPEG_INLINE uint32_t raw(uint32_t, int bits) {
        const uint32_t v = uint32_t(load_be(raw_p - 8) >> raw_shift) & ((1U << bits) - 1);
        raw_shift += bits;
        raw_p -= raw_shift >> 3;
        raw_shift &= 7;
        return v;
    }
};

// ---------------------------------------------------------------- probabilities
// Adaptive distribution over 16 symbols: v[j] = 65536 * P(symbol <= j) for j < 15. v[15] counts the first visits down.
struct alignas(32) Row { uint16_t v[16]; };
constexpr int VISITS = 127, SLOWEST = 125; // the learning rate falls like 1 / visits, down to 1 / SLOWEST

struct Tables {
    Row rate[VISITS + 1], flip[16], floor, last;
    Tables() {
        for (int c = 0; c <= VISITS; ++c) for (int j = 0; j < 16; ++j) rate[c].v[j] = j == 15 ? 0 : uint16_t(65536 * 2 / std::min((VISITS - c) * 2 + 3, 2 * SLOWEST));
        for (int s = 0; s < 16; ++s) for (int j = 0; j < 16; ++j) flip[s].v[j] = j >= s && j < 15 ? 0xFFFF : 0;
        for (int j = 0; j < 16; ++j) { floor.v[j] = uint16_t(4 * (j + 1)); last.v[j] = j == 15 ? 0xFFFF : 0; }
    }
};
inline const Tables TABLES;

template <class Coder, int N>
CODEC_JPEG_INLINE int code_symbol(Coder& rc, Row* const (&t)[N], int s) {
    static_assert(N >= 1 && N <= 4);
    alignas(64) uint16_t limits[48];
    uint16_t* const c = limits + 15; // c[j]: range * P(symbol < j); c[1] .. c[16] fill one vector
    c[0] = 0;
#if defined(__AVX2__)
    const auto load = [](const Row& q) { return _mm256_load_si256(reinterpret_cast<const __m256i*>(&q)); };
    __m256i p[N], x;
    for (int i = 0; i < N; ++i) p[i] = load(*t[i]);
    if constexpr (N == 1) x = p[0];
    else if constexpr (N == 2) x = _mm256_avg_epu16(p[0], p[1]);
    else if constexpr (N == 3) x = _mm256_avg_epu16(_mm256_avg_epu16(p[0], p[1]), p[2]);
    else x = _mm256_avg_epu16(_mm256_avg_epu16(p[0], p[1]), _mm256_avg_epu16(p[2], p[3]));
    x = _mm256_add_epi16(_mm256_mulhi_epu16(x, _mm256_set1_epi16(-64)), load(TABLES.floor));
    x = _mm256_or_si256(_mm256_mulhi_epu16(x, _mm256_set1_epi16(int16_t(rc.range))), load(TABLES.last));
    _mm256_store_si256(reinterpret_cast<__m256i*>(c + 1), x);
    c[16] = uint16_t(rc.range);
    if constexpr (!Coder::ENC) {
        const __m256i at = _mm256_set1_epi16(int16_t(rc.at()));
        s = std::popcount(unsigned(_mm256_movemask_epi8(_mm256_cmpeq_epi16(_mm256_min_epu16(x, at), x)))) >> 1; // how many are <= at
    }
#else
    const auto avg = [](unsigned a, unsigned b) { return (a + b + 1) >> 1; };
    for (int j = 0; j < 15; ++j) {
        unsigned x = t[0]->v[j];
        if constexpr (N >= 2) x = avg(x, t[1]->v[j]);
        if constexpr (N == 3) x = avg(x, t[2]->v[j]);
        if constexpr (N == 4) x = avg(x, avg(t[2]->v[j], t[3]->v[j]));
        c[j + 1] = uint16_t(((x * (65536 - 64) >> 16) + TABLES.floor.v[j]) * rc.range >> 16);
    }
    c[16] = uint16_t(rc.range);
    if constexpr (!Coder::ENC) {
        const unsigned at = rc.at();
        s = 0;
        for (int j = 1; j < 16; ++j) s += c[j] <= at;
    }
#endif
    const uint32_t from = c[s], size = uint32_t(c[s + 1]) - from;
    if constexpr (Coder::ENC) rc.put(from, size); else rc.take(from, size);
    // Move every table towards the symbol. x ^ 0xFFFF turns "up to 65535" into "down to 0".
    const Row& flip = TABLES.flip[s];
#if defined(__AVX2__)
    const __m256i fl = load(flip), one = _mm256_set1_epi16(1);
    for (int i = 0; i < N; ++i) {
        const __m256i y = _mm256_xor_si256(p[i], fl), step = _mm256_add_epi16(_mm256_mulhi_epu16(y, load(TABLES.rate[t[i]->v[15]])), one);
        _mm256_store_si256(reinterpret_cast<__m256i*>(t[i]), _mm256_xor_si256(_mm256_subs_epu16(y, step), fl));
    }
#else
    for (int i = 0; i < N; ++i) {
        const Row& rate = TABLES.rate[t[i]->v[15]];
        for (int j = 0; j < 16; ++j) {
            const unsigned y = unsigned(t[i]->v[j] ^ flip.v[j]), step = (y * rate.v[j] >> 16) + 1;
            t[i]->v[j] = uint16_t((y > step ? y - step : 0) ^ flip.v[j]);
        }
    }
#endif
    return s;
}

// Probability of a 1 in the upper 16 bits, learning rate (of 32768) in the lower.
struct BitCounter {
    uint32_t s = 32768U << 16 | 20000;
    template <class Coder>
    CODEC_JPEG_INLINE int code(Coder& rc, int b) {
        const int p = int(s >> 16), r = int(s & 0xFFFF);
        b = rc.bit(uint32_t(p), b);
        s = uint32_t(p + (((36 + (-b & 65464) - p) * r) >> 15)) << 16 | uint32_t(std::max(r - ((r * r) >> 15), 400));
        return b;
    }
};

// Sizes 0 .. 7 have a symbol each, larger ones share a symbol and send their low bits.
constexpr int FIRST[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 24, 32, 64, 128, 256};
constexpr int LOW_BITS[16] = {0, 0, 0, 0, 0, 0, 0, 0, 2, 2, 3, 3, 5, 6, 7, 16};
constexpr int16_t TYPICAL[16] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 13, 19, 27, 45, 90, 180, 360};
constexpr auto SYMBOL = [] {
    std::array<uint8_t, 256> t{};
    for (int v = 0, s = 0; v < 256; ++v) { while (s < 15 && FIRST[s + 1] <= v) ++s; t[size_t(v)] = uint8_t(s); }
    return t;
}();
inline int symbol(int v) { return v < 256 ? SYMBOL[size_t(v)] : 15; }

inline int sign(int x) { return (x > 0) + 2 * (x < 0); }

// 0, 1, 2, 3, then two steps per octave
constexpr auto LOG = [] {
    std::array<uint8_t, 4096> t{};
    for (int v = 0; v < 4096; ++v) {
        int e = 0;
        while ((v >> e) > 1) ++e;
        t[size_t(v)] = uint8_t(v < 4 ? v : 2 * e + ((v >> (e - 1)) & 1));
    }
    return t;
}();
inline int log_step(int v, int most) { return std::min<int>(LOG[size_t(std::min(v, 4095))], most); }

// Estimated size (64 = 1.0) -> 0 .. LEVELS - 1, two steps per octave: level n starts at 64 * (2^(n/2 - 4) - 0.06).
constexpr int LEVELS = 28;
constexpr int LEVEL_START[LEVELS] = {0,   2,   4,    7,    12,   19,   28,   41,   60,   87,    124,   177,   252,   358,
                                     508, 720, 1020, 1444, 2044, 2892, 4092, 5789, 8188, 11581, 99999, 99999, 99999, 99999};
constexpr auto LEVEL = [] {
    std::array<uint8_t, 8192> t{};
    for (int v = 0, n = 0; v < 8192; ++v) { while (n + 1 < LEVELS && LEVEL_START[n + 1] <= v) ++n; t[size_t(v)] = uint8_t(n); }
    return t;
}();
inline int level(int e) { return LEVEL[size_t(std::min(e, 8191))]; }

// ---------------------------------------------------------------- arithmetic on whole blocks (int16, raster order)
inline int16_t sat16(int v) { return int16_t(std::clamp(v, -32768, 32767)); }

#if defined(__AVX2__)
inline __m128i load8(const int16_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
inline void store8(int16_t* p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }
inline void store8(int16_t* p, __m256i v) { store8(p, _mm_packs_epi32(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1))); }
inline __m256i pairs(__m128i a, __m128i b) { return _mm256_set_m128i(_mm_unpackhi_epi16(a, b), _mm_unpacklo_epi16(a, b)); }
inline __m256i weights(int a, int b) { return _mm256_set1_epi32(int(uint32_t(uint16_t(a)) | uint32_t(b) << 16)); }
#endif

inline void transpose(const int16_t* a, int16_t* o) {
#if defined(__AVX2__)
    __m128i t[8];
    for (int i = 0; i < 4; ++i) {
        t[2 * i] = _mm_unpacklo_epi16(load8(a + 16 * i), load8(a + 16 * i + 8));
        t[2 * i + 1] = _mm_unpackhi_epi16(load8(a + 16 * i), load8(a + 16 * i + 8));
    }
    for (int h = 0; h < 2; ++h) {
        const __m128i a0 = _mm_unpacklo_epi32(t[h], t[2 + h]), a1 = _mm_unpackhi_epi32(t[h], t[2 + h]);
        const __m128i b0 = _mm_unpacklo_epi32(t[4 + h], t[6 + h]), b1 = _mm_unpackhi_epi32(t[4 + h], t[6 + h]);
        store8(o + 32 * h, _mm_unpacklo_epi64(a0, b0));
        store8(o + 32 * h + 8, _mm_unpackhi_epi64(a0, b0));
        store8(o + 32 * h + 16, _mm_unpacklo_epi64(a1, b1));
        store8(o + 32 * h + 24, _mm_unpackhi_epi64(a1, b1));
    }
#else
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) o[x * 8 + y] = a[y * 8 + x];
#endif
}

// Inverse DCT, scaled by 8
inline void inverse_dct(const int16_t* f, int16_t* px) {
#if defined(__AVX2__)
    static constexpr auto B = [] {
        std::array<std::array<int16_t, 16>, 4> b{};
        for (int p = 0; p < 4; ++p) for (int x = 0; x < 16; ++x) b[size_t(p)][size_t(x)] = int16_t(BASIS[2 * p + (x & 1)][x / 2]);
        return b;
    }();
    __m128i t[8];
    __m256i w[4];
    for (int p = 0; p < 4; ++p) w[p] = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(B[size_t(p)].data()));
    for (int v = 0; v < 8; ++v) {
        const __m256i g = _mm256_broadcastsi128_si256(load8(f + 8 * v));
        const __m256i a = _mm256_add_epi32(_mm256_madd_epi16(_mm256_shuffle_epi32(g, 0x00), w[0]), _mm256_madd_epi16(_mm256_shuffle_epi32(g, 0x55), w[1]));
        const __m256i b = _mm256_add_epi32(_mm256_madd_epi16(_mm256_shuffle_epi32(g, 0xAA), w[2]), _mm256_madd_epi16(_mm256_shuffle_epi32(g, 0xFF), w[3]));
        const __m256i s = _mm256_srai_epi32(_mm256_add_epi32(_mm256_add_epi32(a, b), _mm256_set1_epi32(1024)), 11);
        t[v] = _mm_packs_epi32(_mm256_castsi256_si128(s), _mm256_extracti128_si256(s, 1));
    }
    const __m256i a = pairs(t[0], t[2]), b = pairs(t[4], t[6]), c = pairs(t[1], t[3]), d = pairs(t[5], t[7]);
    for (int y = 0; y < 4; ++y) { // odd frequencies change sign in the lower half
        const __m256i e = _mm256_add_epi32(_mm256_add_epi32(_mm256_madd_epi16(a, weights(BASIS[0][y], BASIS[2][y])), _mm256_madd_epi16(b, weights(BASIS[4][y], BASIS[6][y]))), _mm256_set1_epi32(2048));
        const __m256i o = _mm256_add_epi32(_mm256_madd_epi16(c, weights(BASIS[1][y], BASIS[3][y])), _mm256_madd_epi16(d, weights(BASIS[5][y], BASIS[7][y])));
        store8(px + 8 * y, _mm256_srai_epi32(_mm256_add_epi32(e, o), 12));
        store8(px + 8 * (7 - y), _mm256_srai_epi32(_mm256_sub_epi32(e, o), 12));
    }
#else
    int32_t t[64];
    for (int v = 0; v < 8; ++v) for (int x = 0; x < 8; ++x) {
        int32_t s = 1024;
        for (int u = 0; u < 8; ++u) s += f[v * 8 + u] * BASIS[u][x];
        t[v * 8 + x] = sat16(s >> 11);
    }
    for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
        uint32_t s = 2048;
        for (int v = 0; v < 8; ++v) s += uint32_t(t[v * 8 + x] * BASIS[v][y]);
        px[y * 8 + x] = sat16(int32_t(s) >> 12);
    }
#endif
}

#if defined(__AVX2__)
// The weighted sum of each row
inline __m256i row_sums(const int16_t* f, __m256i w) {
    const auto two = [&](int i) { return _mm256_madd_epi16(_mm256_set_m128i(load8(f + 8 * i + 32), load8(f + 8 * i)), w); }; // rows i and i + 4
    return _mm256_hadd_epi32(_mm256_hadd_epi32(two(0), two(1)), _mm256_hadd_epi32(two(2), two(3)));
}
#endif

// The value of each column at the lower block edge (ROWS: of each row at the right edge), scaled by 1024: 724 * row 0 - 1024 * row 1 + 1024 * row 2 - ...
template <bool ROWS>
inline void edge_value(const int16_t* f, int32_t* o) {
#if defined(__AVX2__)
    if constexpr (ROWS) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(o), row_sums(f, _mm256_setr_epi16(724, -1024, 1024, -1024, 1024, -1024, 1024, -1024, 724, -1024, 1024, -1024, 1024, -1024, 1024, -1024)));
        return;
    }
    __m256i s = _mm256_madd_epi16(pairs(load8(f + 56), _mm_setzero_si128()), weights(-1, 1));
    for (int j = 1; j < 7; j += 2) s = _mm256_add_epi32(s, _mm256_madd_epi16(pairs(load8(f + 8 * j), load8(f + 8 * j + 8)), weights(-1, 1)));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(o), _mm256_add_epi32(_mm256_mullo_epi32(_mm256_cvtepi16_epi32(load8(f)), _mm256_set1_epi32(724)), _mm256_slli_epi32(s, 10)));
#else
    for (int i = 0; i < 8; ++i) {
        o[i] = f[ROWS ? i * 8 : i] * 724;
        for (int j = 1; j < 8; ++j) o[i] += (j & 1 ? -1024 : 1024) * f[ROWS ? i * 8 + j : j * 8 + i];
    }
#endif
}

// What row 0 must be to continue the edge of the block above, and the same in quarter steps. Returns how many are at least one half.
template <bool ROWS>
inline int predict_edge(const int32_t* edge, const int16_t* f, const int16_t* half, const uint16_t* per_step, int32_t* pred, uint16_t* size, uint16_t* quarters) {
#if defined(__AVX2__)
    __m256i s;
    if constexpr (ROWS) s = row_sums(f, _mm256_setr_epi16(0, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1));
    else s = _mm256_madd_epi16(pairs(load8(f + 56), _mm_setzero_si128()), weights(1, 1));
    if constexpr (!ROWS) for (int j = 1; j < 7; j += 2) s = _mm256_add_epi32(s, _mm256_madd_epi16(pairs(load8(f + 8 * j), load8(f + 8 * j + 8)), weights(1, 1)));
    s = _mm256_sub_epi32(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(edge)), _mm256_slli_epi32(s, 10));
    const __m256i p = _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_srai_epi32(s, 6), _mm256_set1_epi32(181)), 11);
    const __m256i m = _mm256_min_epi32(_mm256_abs_epi32(p), _mm256_set1_epi32(16383));
    const __m128i a = _mm_packs_epi32(_mm256_castsi256_si128(m), _mm256_extracti128_si256(m, 1));
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(pred), p);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(size), a);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(quarters), _mm_mulhi_epu16(_mm_slli_epi16(a, 2), _mm_loadu_si128(reinterpret_cast<const __m128i*>(per_step))));
    return std::popcount(unsigned(_mm_movemask_epi8(_mm_cmpgt_epi16(a, load8(half))))) >> 1;
#else
    int n = 0;
    for (int i = 0; i < 8; ++i) {
        int32_t s = 0;
        for (int j = 1; j < 8; ++j) s += f[ROWS ? i * 8 + j : j * 8 + i];
        s = edge[i] - s * 1024;
        pred[i] = ((s >> 6) * 181) >> 11; // s / 724
        size[i] = uint16_t(std::min(std::abs(pred[i]), 16383));
        quarters[i] = uint16_t(size[i] * 4U * per_step[i] >> 16);
        n += size[i] > half[i];
    }
    return n;
#endif
}

// Two pixel lines next to a block edge, the nearer one first: where they lead to, minus the lines p, p2 on the other side.
inline void continue_lines(const int16_t* a, const int16_t* a2, const int16_t* p, const int16_t* p2, int16_t* e) {
    for (int i = 0; i < 8; ++i) {
        const int slope = int16_t(int16_t(a[i] - a2[i]) - int16_t(p2[i] - p[i])) >> 1;
        e[i] = int16_t(int16_t(a[i] - p[i]) + slope);
    }
}

// Mean of 16 values with the far ones pulled in twice. spread: three times their mean distance from the first mean.
inline int robust_mean(const int16_t* e, int& spread, int& difference) {
    int a = 0, b = 0;
    for (int i = 0; i < 8; ++i) a += e[i];
    for (int i = 8; i < 16; ++i) b += e[i];
    difference = std::abs(a - b) >> 3;
    int mean = (a + b) >> 4;
    for (int pass = 0; pass < 2; ++pass) {
        int d = 0, s = 0;
        for (int i = 0; i < 16; ++i) d += std::abs(e[i] - mean);
        d >>= 4;
        if (!pass) spread = d * 3;
        for (int i = 0; i < 16; ++i) s += std::clamp<int>(e[i], mean - d, mean + d);
        mean = s >> 4;
    }
    return mean;
}

// Bit k: coefficient k is not zero.
inline uint64_t nonzero_mask(const int16_t* z) {
    uint64_t m = 0;
#if defined(__AVX2__)
    for (int i = 0; i < 64; i += 32) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(z + i)), b = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(z + i + 16));
        const __m256i zero = _mm256_cmpeq_epi8(_mm256_permute4x64_epi64(_mm256_packs_epi16(a, b), 0xD8), _mm256_setzero_si256());
        m |= uint64_t(~uint32_t(_mm256_movemask_epi8(zero))) << i;
    }
#else
    for (int k = 0; k < 64; ++k) m |= uint64_t(z[k] != 0) << k;
#endif
    return m;
}
// The zigzag places of the first row and the first column without DC
constexpr uint64_t line_mask(bool column) {
    uint64_t m = 0;
    for (int k = 1; k < 64; ++k) if (column ? !(ZIGZAG[k] & 7) : ZIGZAG[k] < 8) m |= 1ULL << k;
    return m;
}
constexpr uint64_t ROW = line_mask(false), COLUMN = line_mask(true);

// ---------------------------------------------------------------- blocks
struct Plane {
    int bw = 0, bh = 0;        // blocks
    int hs = 1, vs = 1;
    int16_t* coef = nullptr;   // zigzag order; begins with block row first_row
    int first_row = 0;
    uint16_t quant[64]{};      // zigzag order, as in the file
};

struct Counts { uint8_t inner = 0, row = 0, column = 0; }; // coefficients that are not zero: the 7x7 inner ones, first row, first column

// What later blocks need to know about a finished block.
struct Edges {
    int32_t down[8], right[8];                          // see edge_value()
    int16_t bottom[8], bottom2[8], side[8], side2[8];   // the two pixel lines at each edge, 1/8 levels
    Counts n;
};

// The tables of a BlockCoder. A table has `colours` parts of `places` groups; all groups of a part start the same.
struct TableSize { size_t rows, colours, places; };
constexpr TableSize TABLE_SIZES[] = {
    {2 * 64 * LEVELS, 2, 64}, {2 * 64 * LEVELS, 2, 64}, {3 * 64 * 16, 3, 64}, {3 * 64 * 8, 3, 64}, {4096, 1, 1}, {4096, 1, 1}, {4096, 1, 1},
    {4096, 1, 1}, {2048, 1, 1}, {2048, 1, 1}, {32 * LEVELS, 2, 16}, {32 * 24 * 24, 2, 16}, {32 * LEVELS, 2, 2}, {32 * 8 * 24, 2, 16},
    {4096, 2, 2}, {4096, 2, 2}, {4096, 2, 2}, {4096, 1, 1}, {4096, 1, 1}, {4096, 1, 1}, {4096, 1, 1}};

inline const std::vector<Row>& start_rows() {
    static const std::vector<Row> ROWS = [] {
        std::vector<Row> v;
        const uint8_t* run = START_RUNS;
        int left = run[0] + 1;
        for (const TableSize& t : TABLE_SIZES) {
            const size_t group = t.rows / t.colours / t.places;
            for (size_t c = 0; c < t.colours; ++c) {
                const size_t first = v.size();
                for (size_t i = 0; i < group; ++i) {
                    if (!left) { run += 2; left = run[0] + 1; }
                    --left;
                    Row r;
                    for (int j = 0; j < 15; ++j) r.v[j] = uint16_t(START[run[1]][j] * 256 + 128);
                    r.v[15] = uint16_t(VISITS - START[run[1]][15]);
                    v.push_back(r);
                }
                for (size_t i = group; i < group * t.places; ++i) v.push_back(Row(v[first + i % group]));
            }
        }
        return v;
    }();
    return ROWS;
}

template <class Coder>
class BlockCoder {
    static constexpr bool ENC = Coder::ENC;
    static constexpr int16_t ZERO[64]{};
    Coder& shared;
    std::vector<Row>& rows;
    std::vector<BitCounter> bits = std::vector<BitCounter>(BITS);
    Row *inner_place, *inner_count, *inner_block, *low_bits, *count_high[4], *count_low[2], *edge[4], *edge_count[3], *dc[4];
    static constexpr int BITS = 64 * 40 + 4 * 4608 + 3 * 2048;
    std::vector<Counts> counts[2]; // of Y and Cb, for the colour planes coded later
    std::vector<int> dc_cb;        // DC errors of Cb, for Cr

    // The low bits of sizes from 8 up. The top four are learnt per place: pictures saved twice use only some values.
    CODEC_JPEG_INLINE int with_low_bits(Coder& rc, int s, int v, int place) {
        const int n = LOW_BITS[s], x = ENC ? v - FIRST[s] : 0;
        if (s == 15) {
            const uint32_t high = rc.raw(uint32_t(x) >> 8, 8);
            return FIRST[s] + int(high << 8 | rc.raw(uint32_t(x) & 255, 8));
        }
        const int plain = std::max(n - 4, 0);
        Row* const t[1] = {low_bits + place * 8 + s - 8};
        int h = code_symbol(rc, t, x >> plain);
        if (plain) h = h << plain | int(rc.raw(uint32_t(x & ((1 << plain) - 1)), plain));
        return FIRST[s] + h;
    }

public:
    // memory: only to save new allocations when several bands follow each other
    BlockCoder(Coder& c, std::vector<Row>& memory) : shared(c), rows(memory) {
        rows = start_rows(); // a copy
        Row** const to[] = {&inner_place, &inner_count, &inner_block, &low_bits, &count_high[0], &count_high[1], &count_high[2], &count_high[3], &count_low[0], &count_low[1],
                            &edge[0], &edge[1], &edge[2], &edge[3], &edge_count[0], &edge_count[1], &edge_count[2], &dc[0], &dc[1], &dc[2], &dc[3]};
        static_assert(std::size(to) == std::size(TABLE_SIZES));
        size_t at = 0;
        for (size_t i = 0; i < std::size(to); ++i) { *to[i] = rows.data() + at; at += TABLE_SIZES[i].rows; }
    }

    // Codes block rows [y0[c], y1[c]) of every plane. Nothing outside these rows is read.
    void run(Plane* planes, int np, const int* y0, const int* y1) {
        for (int c = 0; c < np; ++c) plane(planes, c, y0, y1[c]);
    }

private:
    void plane(Plane* planes, int c, const int* starts, int y1) {
        Plane& P = planes[c];
        const int cc = c ? 1 : 0, bw = P.bw, y0 = starts[c];
        const size_t up = size_t(bw) * 64;
        const Plane* Y = c ? &planes[0] : nullptr;
        const Plane* B = c == 2 && planes[1].bw == bw && planes[1].bh == P.bh ? &planes[1] : nullptr;
        const int model = c == 2 && !B ? 1 : c;
        Coder rc = std::move(shared); // a local copy, so that its state can stay in registers
        std::vector<Edges> above(size_t(bw) + 2), cur(size_t(bw) + 2);
        std::vector<int> dc_above(size_t(bw), 0);
        int dc_left = 0;
        if (c < 2) counts[c].assign(size_t(bw) * size_t(y1 - y0), Counts{});
        if (c == 1) dc_cb.assign(size_t(bw) * size_t(y1 - y0), 0);

        int step[64], zigzag_of[64];
        for (int k = 0; k < 64; ++k) { zigzag_of[ZIGZAG[k]] = k; step[ZIGZAG[k]] = std::max<int>(1, P.quant[k]); }
        // The 7x7 inner coefficients in zigzag order: their places, the ones their estimate uses, and the weights in steps
        struct Place { uint8_t k, r, from[5]; uint16_t w[5]; } places[49];
        for (int k = 4, n = 0; k < 64; ++k) {
            const int r = ZIGZAG[k], u = r & 7, v = r >> 3;
            if (!u || !v) continue;
            Place& p = places[n++];
            p.k = uint8_t(k);
            p.r = uint8_t(r);
            const int from[5] = {r - 1, r - 8, r - 9, u > 2 ? r - 2 : 0, v > 2 ? r - 16 : 0};
            for (int i = 0; i < 5; ++i) {
                p.from[i] = uint8_t(from[i]);
                p.w[i] = uint16_t(from[i] ? std::min(16383, (INNER[model][r][i] * step[from[i]] * 4 + step[r] / 2) / step[r]) : 0);
            }
        }
        // First row and column: weight of the coefficient next to it and of the prediction from the pixels
        int next_w[2][8], pred_w[2][8];
        int16_t half[2][8];
        uint16_t per_step[2][8];
        for (int d = 0; d < 2; ++d) for (int i = 0; i < 8; ++i) {
            const int r = d ? i * 8 : i, next = r + (d ? 1 : 8);
            next_w[d][i] = std::min(16383, (INNER[model][r][0] * step[next] * 4 + step[r] / 2) / step[r]);
            pred_w[d][i] = INNER[model][r][1] * 256 / step[r];
            half[d][i] = int16_t(i ? std::min(step[r] >> 1, 32767) : 32767);
            per_step[d][i] = uint16_t(std::min(65535, 65536 / step[r]));
        }
        int16_t outer_w[8][64], base[64]; // zigzag order
        for (int k = 0; k < 64; ++k) {
            const uint8_t* w = OUTER[model][ZIGZAG[k]];
            base[k] = int16_t(w[0] >> 2);
            for (int i = 0; i < 8; ++i) outer_w[i][k] = w[i + 1];
        }

        for (int by = y0; by < y1; ++by) {
            cur[0] = Edges{};
            dc_left = 0;
            for (int bx = 0; bx < bw; ++bx) {
                rc.room(1024);
                const size_t at = size_t(by - P.first_row) * bw + bx, in_band = size_t(by - y0) * bw + bx;
                int16_t* const z = P.coef + at * 64;
                if constexpr (!ENC) std::memset(z, 0, 64 * sizeof(int16_t));
                const bool hl = bx > 0, ht = by > y0;
                const int16_t* const zl = hl ? z - 64 : ZERO;
                const int16_t* const zt = ht ? z - up : ZERO;
                const Edges &it = above[size_t(bx) + 1], &il = cur[size_t(bx)], &ic = above[size_t(bx)];
                Edges& me = cur[size_t(bx) + 1];
                const int16_t *zb = B ? B->coef + at * 64 : ZERO, *zy = ZERO;
                Counts ny, nb;
                if (B) nb = counts[1][in_band];
                if (Y) {
                    const int yx = std::min(bx * Y->hs / P.hs, Y->bw - 1), yy = std::min(by * Y->vs / P.vs, Y->bh - 1);
                    zy = Y->coef + (size_t(yy - Y->first_row) * Y->bw + yx) * 64;
                    ny = counts[0][size_t(yy - starts[0]) * Y->bw + yx];
                }

                // ---- expected size of every coefficient from the blocks around it, 64 = 1.0. A missing block is replaced by its neighbour.
                alignas(32) int16_t outer[64];
                {
                    const int16_t *l = hl ? zl : zt, *t = ht ? zt : zl;
                    (c ? outer_estimate<8> : outer_estimate<6>)({l, t, hl && ht ? z - up - 64 : l, ht && bx + 1 < bw ? z - up + 64 : t, bx > 1 ? z - 128 : l, by > y0 + 1 ? z - 2 * up : t, zy, zb}, outer_w, outer);
                }
                alignas(32) int16_t f[64]{}, size[64]{}, px[64], pt[64]; // value, transposed, rough size; pixels without DC, transposed

                // ---- how many of the 7x7 inner coefficients are not zero
                Counts n;
                if constexpr (ENC) {
                    const uint64_t nz = nonzero_mask(z);
                    n.row = uint8_t(std::popcount(nz & ROW)); n.column = uint8_t(std::popcount(nz & COLUMN)); n.inner = uint8_t(std::popcount(nz & ~(ROW | COLUMN | 1)));
                }
                {
                    const int nl = hl ? il.n.inner : it.n.inner, nt = ht ? it.n.inner : il.n.inner, mean = (nl + nt + 1) >> 1, s = cc * 2048;
                    Row* const th[4] = {count_high[0] + s + mean, count_high[1] + s + log_step(nl, 15) * 16 + log_step(nt, 15),
                                        count_high[2] + s + (c == 2 ? 1024 : 0) + nb.inner * 16 + log_step(mean, 15), count_high[3] + s + nl + nt + ic.n.inner + above[size_t(bx) + 2].n.inner};
                    const int high = code_symbol(rc, th, n.inner >> 2), h = (high * 2 + cc) * 64;
                    Row* const tl[2] = {count_low[0] + h + mean, count_low[1] + h + nb.inner};
                    const int v = high * 4 + code_symbol(rc, tl, n.inner & 3);
                    if (v > 49) throw std::runtime_error("LLJ4: bad count");
                    n.inner = uint8_t(v);
                }

                // ---- their sizes, low frequencies first; then the low bits of large ones; then the signs
                uint8_t list[52], symbols[52], large[52];
                int value[52], found = 0, nlarge = 0;
                const int many = log_step(n.inner, 15);
                for (int j = 0, left = n.inner; left > 0; ++j) {
                    if (j == 49) throw std::runtime_error("LLJ4: bad count");
                    const Place& p = places[j];
                    const int o = outer[p.k], i = (p.w[0] * size[p.from[0]] + p.w[1] * size[p.from[1]] + p.w[2] * size[p.from[2]] + p.w[3] * size[p.from[3]] + p.w[4] * size[p.from[4]]) >> 4;
                    const int q = level(base[p.k] + o + i);
                    Row* const t[3] = {inner_block + (c * 64 + p.k) * 16 + many, inner_count + (cc * 64 + n.inner) * LEVELS + q, inner_place + (cc * 64 + p.k) * LEVELS + q};
                    const int s = code_symbol(rc, t, ENC ? symbol(std::abs(int(z[p.k]))) : 0);
                    size[p.r] = TYPICAL[s];
                    list[found] = uint8_t(j);
                    value[found] = symbols[found] = uint8_t(s);
                    large[nlarge] = uint8_t(found);
                    found += s != 0;
                    left -= s != 0;
                    nlarge += s >= 8;
                }
                for (int i = 0; i < nlarge; ++i) {
                    const int e = large[i], k = places[list[e]].k;
                    value[e] = with_low_bits(rc, symbols[e], ENC ? std::abs(int(z[k])) : 0, c * 64 + k);
                }
                {
                    int i = 0;
                    if (c) for (; i < found; ++i) { // colour signs often follow the planes coded before; the rest is random
                        const auto signed_level = [](int v) { return v ? (v > 0) * 4 + std::min(std::abs(v), 4) : 0; };
                        const int k = places[list[i]].k;
                        if (k > 44) break;
                        const int s = B ? signed_level(zb[k]) * 3 + sign(zy[k]) : 27 + signed_level(zy[k]);
                        const int b = bits[size_t(k * 40 + s)].code(rc, ENC ? z[k] < 0 : 0);
                        value[i] = b ? -value[i] : value[i];
                    }
                    do { // signs without a pattern; more than 24 are rare
                        const int m = std::min(found - i, 24);
                        uint32_t s = 0;
                        if constexpr (ENC) for (int j = 0; j < m; ++j) s |= uint32_t(z[places[list[i + j]].k] < 0) << j;
                        s = rc.raw(s, m);
                        for (const int stop = i + m; i < stop; ++i, s >>= 1) { const int b = int(s & 1); value[i] = (value[i] ^ -b) + b; }
                    } while (i < found);
                }
                for (int i = 0; i < found; ++i) {
                    const Place& p = places[list[i]];
                    if constexpr (!ENC) z[p.k] = int16_t(value[i]);
                    f[p.r] = int16_t(std::clamp(value[i] * step[p.r], -16383, 16383));
                }

                // ---- first row (u = 1..7) and first column, predicted from the pixels at the edges
                for (int dir = 0; dir < 2; ++dir) {
                    const int st = dir ? 8 : 1, d = cc * 2 + dir;
                    int32_t pred[8]{};
                    uint16_t pred_size[8]{}, quarters[8]{};
                    int expected = 0;
                    if (dir ? hl : ht) expected = dir ? predict_edge<true>(il.right, f, half[1], per_step[1], pred, pred_size, quarters) : predict_edge<false>(it.down, f, half[0], per_step[0], pred, pred_size, quarters);
                    uint8_t& count = dir ? n.column : n.row;
                    {
                        const int l = dir ? il.n.column : il.n.row, t = dir ? it.n.column : it.n.row, other = c == 2 ? (dir ? nb.column : nb.row) : (dir ? ny.column : ny.row), s = d * 1024;
                        Row* const te[3] = {edge_count[0] + s + (l * 8 + t) * 8 + expected, edge_count[1] + s + (c == 2 ? 512 : 0) + other * 8 + expected,
                                            edge_count[2] + s + many * 8 + expected + (dir ? 128 * (n.row > 3 ? 2 : 1) : 0)};
                        count = uint8_t(code_symbol(rc, te, count));
                        if (count > 7) throw std::runtime_error("LLJ4: bad count");
                    }
                    uint8_t steps[8];
                    found = nlarge = 0;
                    for (int i = 1, left = count; left > 0; ++i) {
                        if (i == 8) throw std::runtime_error("LLJ4: bad count");
                        const int r = i * st, k = zigzag_of[r], place = d * 8 + i;
                        const int near = base[k] + outer[k] + ((next_w[dir][i] * size[r + (dir ? 1 : 8)]) >> 4), q = level(near + ((pred_size[i] * pred_w[dir][i]) >> 10));
                        steps[i] = uint8_t(log_step(quarters[i], 31));
                        const int qp = std::min<int>(steps[i], 23);
                        Row* const t[4] = {edge[0] + place * LEVELS + q, edge[1] + (place * 24 + level(near) * 2 / 3) * 24 + qp, edge[2] + (d * 8 + count) * LEVELS + q, edge[3] + (place * 8 + count) * 24 + qp};
                        const int s = code_symbol(rc, t, ENC ? symbol(std::abs(int(z[k]))) : 0);
                        list[found] = uint8_t(i);
                        value[found] = symbols[found] = uint8_t(s);
                        large[nlarge] = uint8_t(found);
                        found += s != 0;
                        left -= s != 0;
                        nlarge += s >= 8;
                    }
                    for (int i = 0; i < nlarge; ++i) {
                        const int e = large[i], k = zigzag_of[list[e] * st];
                        value[e] = with_low_bits(rc, symbols[e], ENC ? std::abs(int(z[k])) : 0, c * 64 + k);
                    }
                    for (int j = 0; j < found; ++j) {
                        const int i = list[j], r = i * st, k = zigzag_of[r], hint = B ? 1 + sign(zb[k]) : c ? sign(zy[k]) : 0;
                        const int s = (((cc * 3 + sign(pred[i])) * 32 + steps[i]) * 8 + std::min(value[j], 7)) * 3 + sign(dir ? zt[k] : zl[k]);
                        const int b = bits[size_t(64 * 40 + hint * 4608 + s)].code(rc, ENC ? z[k] < 0 : 0), v = b ? -value[j] : value[j];
                        if constexpr (!ENC) z[k] = int16_t(v);
                        f[r] = int16_t(std::clamp(v * step[r], -16383, 16383));
                    }
                }

                // ---- DC, predicted from the pixels on both sides of the block edges
                inverse_dct(f, px);
                transpose(px, pt);
                {
                    const int d0 = step[0], have = (hl ? 1 : 0) + (ht ? 2 : 0), s = cc * 2048;
                    int mean = 0, spread = 0, difference = 0;
                    if (have) {
                        int16_t e[16];
                        if (ht) continue_lines(it.bottom, it.bottom2, px, px + 8, e);
                        if (hl) continue_lines(il.side, il.side2, pt, pt + 8, e + 8);
                        if (!ht) std::copy(e + 8, e + 16, e);
                        if (!hl) std::copy(e, e + 8, e + 8);
                        mean = robust_mean(e, spread, difference);
                    }
                    const int pred = mean >= 0 ? (mean + d0 / 2) / d0 : -((-mean + d0 / 2) / d0); // pixels * 8 have the scale of the DC
                    const int l = zl[0], t = zt[0], med = hl && ht ? std::max(std::min(l, t), std::min(std::max(l, t), l + t - z[-int64_t(up) - 64])) : hl ? l : t;
                    const int off = med - pred, qo = log_step(std::abs(off), 15), qs = log_step(spread / d0, 23), qd = log_step(difference / d0, 15);
                    const int cb = B ? std::clamp(dc_cb[in_band], -31, 31) : 0;
                    Row* const td[4] = {dc[0] + s + (qs * 16 + qd) * 4 + have, dc[1] + s + qo * 32 + qs, dc[2] + s + log_step(std::abs(dc_left) + std::abs(dc_above[size_t(bx)]), 15) * 32 + qs,
                                        dc[3] + s + (c == 2 ? 1024 : 0) + log_step(std::abs(cb), 15) * 32 + qs};
                    int diff = ENC ? z[0] - pred : 0;
                    const int size0 = std::abs(diff);
                    if (ENC && size0 > 65535) throw std::runtime_error("LLJ4: value out of range");
                    int v = code_symbol(rc, td, ENC ? symbol(size0) : 0);
                    if (v) {
                        if (v >= 8) v = with_low_bits(rc, v, size0, c * 64);
                        if (bits[size_t(64 * 40 + 4 * 4608 + c * 2048 + (cb + 32) * 32 + (off < 0 ? 16 : 0) + qo)].code(rc, ENC ? diff < 0 : 0)) v = -v;
                    }
                    if constexpr (!ENC) {
                        diff = v;
                        if (pred + diff < -32768 || pred + diff > 32767) throw std::runtime_error("LLJ4: bad value");
                        z[0] = int16_t(pred + diff);
                    }
                    dc_left = dc_above[size_t(bx)] = diff;
                    if (c == 1) dc_cb[in_band] = diff;
                    f[0] = int16_t(std::clamp(z[0] * d0, -16383, 16383));
                }

                // ---- remember the edges
                edge_value<false>(f, me.down);
                edge_value<true>(f, me.right);
                for (int i = 0; i < 8; ++i) {
                    me.bottom[i] = sat16(px[56 + i] + f[0]); me.bottom2[i] = sat16(px[48 + i] + f[0]);
                    me.side[i] = sat16(pt[56 + i] + f[0]); me.side2[i] = sat16(pt[48 + i] + f[0]);
                }
                me.n = n;
                if (c < 2) counts[c][in_band] = n;
            }
            std::swap(above, cur);
        }
        shared = std::move(rc);
    }

    // Weighted sum of the sizes in eight blocks, all in zigzag order
    template <size_t N>
    static void outer_estimate(const std::array<const int16_t*, 8>& b, const int16_t (&w)[8][64], int16_t* o) {
#if defined(__AVX2__)
        const auto load = [](const int16_t* p) { return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)); };
        for (int k = 0; k < 64; k += 16) {
            __m256i lo = _mm256_setzero_si256(), hi = lo;
            for (size_t i = 0; i < N; i += 2) {
                const __m256i x = _mm256_abs_epi16(load(b[i] + k)), y = _mm256_abs_epi16(load(b[i + 1] + k)), wx = load(w[i] + k), wy = load(w[i + 1] + k);
                lo = _mm256_add_epi32(lo, _mm256_madd_epi16(_mm256_unpacklo_epi16(x, y), _mm256_unpacklo_epi16(wx, wy)));
                hi = _mm256_add_epi32(hi, _mm256_madd_epi16(_mm256_unpackhi_epi16(x, y), _mm256_unpackhi_epi16(wx, wy)));
            }
            _mm256_store_si256(reinterpret_cast<__m256i*>(o + k), _mm256_packs_epi32(_mm256_srai_epi32(lo, 2), _mm256_srai_epi32(hi, 2)));
        }
#else
        for (int k = 0; k < 64; ++k) {
            int32_t s = 0;
            for (size_t i = 0; i < N; ++i) s += int16_t(std::abs(int(b[i][k]))) * w[i][k]; // -32768 stays negative, as in the vector code
            o[k] = sat16(s >> 2);
        }
#endif
    }
};

} // namespace codec_jpeg_ctx
