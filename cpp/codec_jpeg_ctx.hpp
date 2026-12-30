#pragma once
// Context-mixing coder for the quantized DCT blocks of a JPEG file. One template does both directions, so the
// encoder and the decoder cannot drift apart. Integer arithmetic only: every platform makes the same bytes.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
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

// ---------------------------------------------------------------- arithmetic coder (32-bit range, carry-safe)
struct Encoder {
    static constexpr bool ENC = true;
    uint64_t low = 0;
    uint32_t range = 0xFFFFFFFFU;
    uint8_t cache = 0;
    uint64_t pending = 1;
    std::vector<uint8_t> out;
    void shift_low() {
        if (uint32_t(low) < 0xFF000000U || (low >> 32) != 0) {
            uint8_t t = cache;
            do {
                out.push_back(uint8_t(t + uint8_t(low >> 32)));
                t = 0xFF;
            } while (--pending != 0);
            cache = uint8_t(uint32_t(low) >> 24);
        }
        ++pending;
        low = uint32_t(low) << 8;
    }
    int code(uint32_t p1, int bit) { // p1: probability of a 1, 1..65535
        const uint32_t bound = (range >> 16) * p1;
        if (bit) range = bound;
        else { low += bound; range -= bound; }
        while (range < (1U << 24)) { range <<= 8; shift_low(); }
        return bit;
    }
    void finish() { for (int i = 0; i < 5; ++i) shift_low(); }
};

struct Decoder {
    static constexpr bool ENC = false;
    const uint8_t* p;
    const uint8_t* end;
    uint32_t range = 0xFFFFFFFFU, value = 0;
    int missing = 0;
    Decoder(const uint8_t* d, size_t n) : p(d), end(d + n) { for (int i = 0; i < 5; ++i) value = (value << 8) | next(); }
    uint8_t next() {
        if (p < end) return *p++;
        if (++missing > 8) throw std::runtime_error("LLJ2: the data ends too early");
        return 0;
    }
    int code(uint32_t p1, int) {
        const uint32_t bound = (range >> 16) * p1;
        int bit;
        if (value < bound) { range = bound; bit = 1; }
        else { value -= bound; range -= bound; bit = 0; }
        while (range < (1U << 24)) { range <<= 8; value = (value << 8) | next(); }
        return bit;
    }
};

// ---------------------------------------------------------------- probabilities
constexpr int R0 = 20480; // learning rate of a new counter, of 32768
constexpr int RMIN = 270; // lowest learning rate
constexpr int RK = 26000; // how fast the rate falls, of 32768
constexpr int EK = 6; // smaller: the weights learn faster
constexpr int NC = 7;      // contexts per decision; a constant is the eighth input
constexpr int P_BITS = 16; // log2 of the counters per context

// A counter: probability of a 1 in the upper 16 bits, learning rate (of 32768) in the lower. The rate falls with every
// visit, roughly like 1/n, down to RMIN.
using Slot = uint32_t;
constexpr Slot FRESH = 32768U << 16 | R0;

// 256 * log2(p / (1 - p)), with log2 taken as linear between powers of two: the exponent and mantissa bits of a float.
inline int32_t log_bits(uint32_t v) {
    const int e = 31 - __builtin_clz(v);
    return int32_t(uint32_t(e + 127) << 23 | ((v << (23 - e)) & 0x7FFFFF));
}

struct Tables {
    uint16_t squash[8192]; // input: 256 * log2(p / (1 - p)) + 4096, output: 16-bit probability
    Tables() {
        // 2^(-1/256) by repeated multiplication in fixed point: the same table on every platform.
        constexpr uint64_t ONE = 1ULL << 30;
        uint64_t e = ONE;
        for (int i = 0; i < 4096; ++i) {
            const uint32_t p = uint32_t((65536ULL * ONE + (ONE + e) / 2) / (ONE + e));
            squash[4096 + i] = uint16_t(std::min<uint32_t>(p, 65535 - 16));
            squash[4095 - i] = uint16_t(65536 - squash[4096 + i]);
            e = (e * 1070838475ULL + (ONE >> 1)) >> 30;
        }
    }
};
inline const Tables TABLES;

template <class Coder>
struct Model {
    static constexpr bool ENC = Coder::ENC;
    static constexpr int SEL_A = 4096, SEL_B = 2048, ONE_W = 8192; // weights: 8192 = 1.0
    Coder& rc;
    std::vector<Slot> slot_mem = std::vector<Slot>((size_t(NC) << P_BITS) + 16, FRESH);
    Slot* slots = reinterpret_cast<Slot*>((reinterpret_cast<uintptr_t>(slot_mem.data()) + 63) & ~uintptr_t(63));
    uint32_t base[NC]{};
    std::vector<int16_t> wa = std::vector<int16_t>(size_t(SEL_A) * 8, int16_t(ONE_W / 4)), wb = std::vector<int16_t>(size_t(SEL_B) * 8, int16_t(ONE_W / 4));
    std::vector<uint16_t> apm = std::vector<uint16_t>(1024 * 33);
    int sel_a = 0, sel_b = 0, sel_apm = 0;

    explicit Model(Coder& c) : rc(c) {
        for (int i = 0; i < 1024; ++i) for (int j = 0; j < 33; ++j) apm[size_t(i) * 33 + j] = TABLES.squash[std::min(8191, j * 256)];
    }
    // A context picks a 64-byte line of 16 counters; other lines hold the rarer decisions of the same symbol.
    void ctx(int i, uint32_t v) {
        const uint32_t h = (v + 1 + (uint32_t(i) << 28)) * 0x9E3779B1U;
        base[i] = uint32_t(i) << P_BITS | ((h >> (32 - P_BITS)) & ~15U);
        __builtin_prefetch(&slots[base[i]]);
    }

    // node: which decision inside the current symbol, below 64
    int bit(int node, int b) {
        const uint32_t off = uint32_t(node & 15) | (uint32_t(node >> 4) * 0x5A70U & ((1U << P_BITS) - 16));
        Slot* const s0 = &slots[base[0] ^ off]; Slot* const s1 = &slots[base[1] ^ off]; Slot* const s2 = &slots[base[2] ^ off];
        Slot* const s3 = &slots[base[3] ^ off]; Slot* const s4 = &slots[base[4] ^ off]; Slot* const s5 = &slots[base[5] ^ off];
        Slot* const s6 = &slots[base[6] ^ off];
        int16_t* const a = &wa[size_t((sel_a * 64 + node) & (SEL_A - 1)) * 8];
        int16_t* const w = &wb[size_t((sel_b * 64 + node) & (SEL_B - 1)) * 8];
#if defined(__AVX2__)
        const __m256i slot = _mm256_setr_epi32(int(*s0), int(*s1), int(*s2), int(*s3), int(*s4), int(*s5), int(*s6), int(32768U << 16));
        const __m256i vp = _mm256_srli_epi32(slot, 16), vr = _mm256_and_si256(slot, _mm256_set1_epi32(0xFFFF));
        // stretch: p is never 0 or 65536
        const __m256i st = _mm256_srai_epi32(_mm256_sub_epi32(_mm256_castps_si256(_mm256_cvtepi32_ps(vp)), _mm256_castps_si256(_mm256_cvtepi32_ps(_mm256_sub_epi32(_mm256_set1_epi32(65536), vp)))), 15);
        // trust: 1 - 1.6 * rate
        const __m256i trust = _mm256_sub_epi32(_mm256_set1_epi32(32767), _mm256_srai_epi32(_mm256_mullo_epi32(vr, _mm256_set1_epi32(26214)), 14));
        const __m128i st16 = _mm_packs_epi32(_mm256_castsi256_si128(st), _mm256_extracti128_si256(st, 1));
        const __m128i tr16 = _mm_packs_epi32(_mm256_castsi256_si128(trust), _mm256_extracti128_si256(trust, 1));
        const __m128i in = _mm_insert_epi16(_mm_mulhrs_epi16(st16, tr16), 256, 7);
        const __m128i va = _mm_loadu_si128(reinterpret_cast<const __m128i*>(a)), vw = _mm_loadu_si128(reinterpret_cast<const __m128i*>(w));
        __m128i t = _mm_hadd_epi32(_mm_madd_epi16(in, va), _mm_madd_epi16(in, vw));
        t = _mm_srai_epi32(_mm_hadd_epi32(t, t), 13);
        const int da = _mm_cvtsi128_si32(t), db = _mm_extract_epi32(t, 1);
#else
        Slot* const s[NC] = {s0, s1, s2, s3, s4, s5, s6};
        int in[8];
        for (int i = 0; i < NC; ++i) {
            const uint32_t p = *s[i] >> 16, r = *s[i] & 0xFFFF;
            const int st = (log_bits(p) - log_bits(65536 - p)) >> 15, trust = std::clamp(32767 - int(r * 26214U >> 14), -32768, 32767);
            in[i] = (st * trust + 16384) >> 15;
        }
        in[7] = 256;
        int da = 0, db = 0;
        for (int i = 0; i < 8; ++i) { da += in[i] * a[i]; db += in[i] * w[i]; }
        da >>= 13; db >>= 13;
#endif
        const int xa = std::clamp(da, -4095, 4095) + 4096, xb = std::clamp(db, -4095, 4095) + 4096;
        const int x = (xa + xb) >> 1, fr = x & 255;
        uint16_t* const q = &apm[size_t((sel_apm * 64 + node) & 1023) * 33 + size_t(x >> 8)];
        const int pq = (q[0] * (256 - fr) + q[1] * fr) >> 8;
        const int p = std::clamp((TABLES.squash[x] + pq + 1) >> 1, 32, 65536 - 32);
        b = rc.code(uint32_t(p), b);
        const int target = -b & 0xFFFF, full = b << 16;
        const int ea = (full - TABLES.squash[xa] + (1 << (EK - 1))) >> EK, eb = (full - TABLES.squash[xb] + (1 << (EK - 1))) >> EK;
        uint16_t& u = q[fr >> 7];
        u = uint16_t(u + ((target - u) >> 6));
#if defined(__AVX2__)
        const __m128i in4 = _mm_slli_epi16(in, 3);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(a), _mm_adds_epi16(va, _mm_mulhrs_epi16(in4, _mm_set1_epi16(int16_t(ea)))));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(w), _mm_adds_epi16(vw, _mm_mulhrs_epi16(in4, _mm_set1_epi16(int16_t(eb)))));
        // p += (target - p) * rate, kept inside 32..65503; rate -= rate^2 * RK, not below RMIN
        const __m256i goal = _mm256_set1_epi32(b ? 65503 : 32);
        const __m256i np = _mm256_add_epi32(vp, _mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(goal, vp), vr), 15));
        const __m256i dr = _mm256_mulhrs_epi16(_mm256_mulhrs_epi16(vr, vr), _mm256_set1_epi32(RK));
        const __m256i nr = _mm256_max_epi32(_mm256_sub_epi32(vr, dr), _mm256_set1_epi32(RMIN));
        const __m256i res = _mm256_or_si256(_mm256_slli_epi32(np, 16), nr);
        const __m128i lo = _mm256_castsi256_si128(res), hi = _mm256_extracti128_si256(res, 1);
        *s0 = uint32_t(_mm_cvtsi128_si32(lo)); *s1 = uint32_t(_mm_extract_epi32(lo, 1)); *s2 = uint32_t(_mm_extract_epi32(lo, 2)); *s3 = uint32_t(_mm_extract_epi32(lo, 3));
        *s4 = uint32_t(_mm_cvtsi128_si32(hi)); *s5 = uint32_t(_mm_extract_epi32(hi, 1)); *s6 = uint32_t(_mm_extract_epi32(hi, 2));
#else
        for (int i = 0; i < 8; ++i) {
            const int in4 = int16_t(in[i] * 8);
            a[i] = int16_t(std::clamp(a[i] + ((in4 * ea + 16384) >> 15), -32768, 32767));
            w[i] = int16_t(std::clamp(w[i] + ((in4 * eb + 16384) >> 15), -32768, 32767));
        }
        const int goal = b ? 65503 : 32;
        for (int i = 0; i < NC; ++i) {
            const int p0 = int(*s[i] >> 16), r = int(*s[i] & 0xFFFF);
            const int dr = (((r * r + 16384) >> 15) * RK + 16384) >> 15;
            *s[i] = uint32_t(p0 + (((goal - p0) * r) >> 15)) << 16 | uint32_t(std::max(r - dr, RMIN));
        }
#endif
        return b;
    }

    // One counter, no mixing: for decisions that are close to random.
    std::vector<uint16_t> plain = std::vector<uint16_t>((3 * 64 + 1) * LOW_VALUES, 32768);
    int cheap(int i, int b) {
        uint16_t& p = plain[size_t(i)];
        b = rc.code(p, b);
        p = uint16_t(p + (((b ? 65503 : 32) - p) >> 6));
        return b;
    }

    // Magnitude 0..: zero flag, unary exponent, then the bits below the top one.
    static constexpr int LOW_VALUES = 256;
    // place: component * 64 + coefficient
    int magnitude(int v, int max_exp, int place) {
        if (!bit(0, ENC ? v != 0 : 0)) return 0;
        int e = 0;
        const int ve = ENC ? 31 - __builtin_clz(unsigned(v)) : 0;
        while (bit(1 + std::min(e, 11), ENC ? ve > e : 0)) {
            if (++e > max_exp) throw std::runtime_error("LLJ2: bad value");
        }
        int r = 1;
        if (e > 0) r = 2 + bit(14 + std::min(e, 9), ENC ? (v >> (e - 1)) & 1 : 0); // the bit below the top one
        for (int i = e - 2; i >= 0; --i) {
            // Pictures saved as JPEG twice use only some of the values, so the counter knows the exact value so far.
            const int c = r < LOW_VALUES ? (place + 1) * LOW_VALUES + r : std::min(e, 15) * 16 + std::min(i, 15);
            r = r * 2 + cheap(c, ENC ? (v >> i) & 1 : 0);
        }
        return r;
    }
    static constexpr int SIGN = 60;
};

inline int ilog(int v) { return v == 0 ? 0 : 32 - __builtin_clz(unsigned(v)); }
// Finer: 0,1,2,3,4,5-6,7-8,... two steps per octave
constexpr auto QLOG = [] {
    std::array<uint8_t, 4096> t{};
    for (int v = 0; v < 4096; ++v) {
        int e = 0;
        while ((v >> e) > 1) ++e;
        t[size_t(v)] = uint8_t(v < 4 ? v : 2 * e + ((v >> (e - 1)) & 1));
    }
    return t;
}();
inline int qlog(int v) { return QLOG[size_t(std::min(v, 4095))]; }

struct Plane {
    int bw = 0, bh = 0;        // blocks
    int hs = 1, vs = 1;
    int16_t* coef = nullptr;   // zigzag order
    uint16_t quant[64]{};      // zigzag order, as in the file
};

// What later blocks need to know about a finished block.
struct Info {
    int16_t bottom[8], bottom2[8], right[8], right2[8]; // two pixel lines at the edges, 1/8 levels
    int32_t edge_down[8];   // sum over v of (-1)^v F[u][v]: the value at the lower edge, per u
    int32_t edge_right[8];
    uint8_t n77 = 0, nrow = 0, ncol = 0;
};

template <class Coder>
struct BlockCoder {
    static constexpr bool ENC = Coder::ENC;
    Coder& rc;
    std::unique_ptr<Model<Coder>> m;
    struct Counts { uint8_t n77 = 0, nrow = 0, ncol = 0; };
    std::vector<Counts> counts[2]; // of Y and Cb, for the colour planes coded later
    explicit BlockCoder(Coder& c) : rc(c), m(std::make_unique<Model<Coder>>(c)) {}

    // Codes block rows [y0[c], y1[c]) of every plane. Nothing outside these rows is read.
    void run(Plane* pl, int np, const int* y0, const int* y1) {
        for (int c = 0; c < np; ++c) plane(pl, c, y0, y1[c]);
    }

    void plane(Plane* pl, int c, const int* y0s, int y1) {
        Model<Coder>& M = *m;
        Plane& P = pl[c];
        const int cc = c ? 1 : 0, bw = P.bw, y0 = y0s[c];
        std::vector<Info> above(size_t(bw) + 2), cur(size_t(bw) + 2);
        if (c < 2) counts[c].assign(size_t(bw) * size_t(y1 - y0), Counts{});
        int32_t dq[64], f[64], af[64], rec[64]; // step, value, magnitude, and 65536 / step
        static const int16_t ZERO[64]{};
        int inv[64];
        for (int k = 0; k < 64; ++k) { inv[ZIGZAG[k]] = k; dq[ZIGZAG[k]] = std::max<int>(1, P.quant[k]); rec[ZIGZAG[k]] = 65536 / dq[ZIGZAG[k]]; }
        // |value| in units of a step, never above 8191
        const auto rel = [&](int v, int r) { return int((int64_t(v) * rec[r]) >> 16); };
        const Plane* Y = c ? &pl[0] : nullptr;
        const Plane* B = c == 2 && pl[1].bw == bw && pl[1].bh == P.bh ? &pl[1] : nullptr;

        for (int by = y0; by < y1; ++by) {
            for (int bx = 0; bx < bw; ++bx) {
                int16_t* z = P.coef + (size_t(by) * bw + bx) * 64;
                const bool hl = bx > 0, ht = by > y0;
                const int16_t* zl = hl ? z - 64 : ZERO;
                const int16_t* zt = ht ? z - size_t(bw) * 64 : ZERO;
                const int16_t* zc = hl && ht ? z - size_t(bw) * 64 - 64 : ZERO;
                const int16_t* zr = ht && bx + 1 < bw ? z - size_t(bw) * 64 + 64 : ZERO;
                const Info& it = above[size_t(bx) + 1];
                const Info& il = cur[size_t(bx)];
                const Info& ic = above[size_t(bx)];
                Info& me = cur[size_t(bx) + 1];
                const int16_t* zb = B ? B->coef + (size_t(by) * bw + bx) * 64 : ZERO;
                const int16_t* zy = ZERO;
                Counts cy, cb;
                if (B) cb = counts[1][size_t(by - y0) * bw + bx];
                if (Y) {
                    const int yx = std::min(bx * Y->hs / P.hs, Y->bw - 1), yy = std::min(by * Y->vs / P.vs, Y->bh - 1);
                    zy = Y->coef + (size_t(yy) * Y->bw + yx) * 64;
                    cy = counts[0][size_t(yy - y0s[0]) * Y->bw + yx];
                }
                const int have = (hl ? 1 : 0) + (ht ? 2 : 0);
                std::memset(f, 0, sizeof f);
                std::memset(af, 0, sizeof af);
                int16_t nbr[64]; // weighted magnitude of the same coefficient in the neighbours, 4 = one step
                {
                    const int wl = hl && ht ? 13 : hl ? 32 : 0, wt = hl && ht ? 13 : hl ? 0 : 32, wc = hl && ht ? 6 : 0;
                    for (int k = 0; k < 64; ++k) nbr[k] = int16_t(std::min((wl * std::abs(int(zl[k])) + wt * std::abs(int(zt[k])) + wc * std::abs(int(zc[k]))) >> 3, 4095));
                }

                // ---- how many of the 7x7 coefficients are not zero
                int n77 = 0, nrow = 0, ncol = 0, bn77 = cb.n77;
                if constexpr (ENC) for (int k = 1; k < 64; ++k) if (z[k]) { const int r = ZIGZAG[k]; if (r < 8) ++nrow; else if (!(r & 7)) ++ncol; else ++n77; }
                const int nl = hl ? il.n77 : it.n77, nt = ht ? it.n77 : il.n77;
                const int navg = (nl + nt + 1) >> 1;
                {
                    const int s = cc * 0x100000;
                    M.ctx(0, s + nl * 64 + nt); M.ctx(1, s + qlog(nl) * 32 + qlog(ic.n77) * 1024 + qlog(nt));
                    M.ctx(2, s + (c == 2 ? 0x80000 : 0) + bn77 * 16 + qlog(navg)); M.ctx(3, s + il.nrow * 8 + il.ncol + it.nrow * 64 + it.ncol * 512);

                    M.ctx(4, s + (nl + nt + ic.n77 + above[size_t(bx) + 2].n77)); M.ctx(5, s + nt); M.ctx(6, s + nl);
                    M.sel_a = 0 + cc; M.sel_b = 0; M.sel_apm = 0;
                    int node = 1;
                    for (int i = 5; i >= 0; --i) node = node * 2 + M.bit(node, (n77 >> i) & 1);
                    n77 = node - 64;
                    if (n77 > 49) throw std::runtime_error("LLJ2: bad count");
                }

                // ---- the 7x7 coefficients, low frequencies first
                int left = n77;
                int seen = 0; // sum of magnitudes so far
                for (int k = 4; k < 64 && left > 0; ++k) {
                    const int r = ZIGZAG[k], u = r & 7, v = r >> 3;
                    if (!u || !v) continue;
                    const int L = zl[k], Tt = zt[k], Cc = zc[k], R = zr[k];
                    const int aL = std::abs(L), aT = std::abs(Tt), aC = std::abs(Cc), aR = std::abs(R);
                                        const int q1 = QLOG[size_t(nbr[k])];
                    // finished neighbours inside this block, in real units relative to this coefficient's step
                    const int i1 = af[r - 1] + af[r - 8], i2 = af[r - 9] + af[(u > 2) ? r - 2 : 0] + af[(v > 2) ? r - 16 : 0];
                    const int q2 = qlog(rel((2 * i1 + i2) * 2, r));
                    const int aB = std::abs(zb[k]), aY = std::abs(zy[k]);
                    const int pos = cc * 64 + k, lf = std::min(left, 15), rem = 64 - k;
                    const int dens = std::min(15, left * 16 / rem);

                    M.ctx(0, pos * 64 + lf);

                    M.ctx(1, (dens * 32 + std::min(q1, 31)) * 32 + std::min(q2, 31) + cc * 0x100000);

                    M.ctx(2, (pos * 16 + (c ? std::min(c == 2 ? aB : aY, 15) : std::min(aR, 15))) * 32 + std::min(q1, 31) + (c == 2 ? 0x800000 : 0));
                    M.ctx(3, (left * 64 + k) * 2 + cc);

                    M.ctx(4, (pos * 32 + qlog(seen)) * 16 + dens);
                    M.ctx(5, ((qlog(aL + aT + aC + aR) * 32 + std::min(q2, 31)) * 64 + left) * 2 + cc);
                    M.ctx(6, (pos * 16 + std::min(qlog(rel(af[r - 1] * 2, r)), 15)) * 16 + std::min(qlog(rel(af[r - 8] * 2, r)), 15));

                    M.sel_a = 2 + cc * 16 + std::min(q1, 15); M.sel_b = 1 + std::min(dens, 15); M.sel_apm = 1 + std::min(q1 >> 1, 7);
                    int a = M.magnitude(ENC ? std::abs(int(z[k])) : 0, 14, c * 64 + k);
                    if (a) {
                        const auto sg = [](int x) { return x > 0 ? 1 : x < 0 ? 2 : 0; };
                        M.ctx(0, pos * 9 + sg(L) * 3 + sg(Tt)); M.ctx(1, pos * 9 + sg(zb[k]) * 3 + sg(zy[k]));
                        M.ctx(2, pos * 9 + sg(f[r - 1]) * 3 + sg(f[r - 8])); M.ctx(3, pos * 27 + sg(L) * 9 + sg(Tt) * 3 + sg(Cc));
                        M.ctx(4, pos * 27 + sg(f[r - 9]) * 9 + sg(f[r - 1]) * 3 + sg(f[r - 8]));

                        M.ctx(5, pos * 9 + sg(u > 2 ? f[r - 2] : 0) * 3 + sg(v > 2 ? f[r - 16] : 0)); M.ctx(6, (sg(zy[k]) * 16 + std::min(aY, 15)) * 64 + k);
                        M.sel_a = 40 + c; M.sel_b = 18 + c; M.sel_apm = 10;
                        if (M.bit(M.SIGN, ENC ? z[k] < 0 : 0)) a = -a;
                        --left;
                    }
                    if constexpr (!ENC) z[k] = int16_t(a);
                    seen += std::abs(a);
                    f[r] = std::clamp(a * dq[r], -16383, 16383);
                    af[r] = std::abs(f[r]);
                }
                if (left) throw std::runtime_error("LLJ2: bad count");

                // ---- first row (u = 1..7) and first column, predicted from the pixels at the edges
                for (int dir = 0; dir < 2; ++dir) {
                    const int st = dir ? 8 : 1;                    // step along this edge
                    const int ot = dir ? 1 : 8;                    // step across it
                    const Info& nbI = dir ? il : it;               // the block across the edge
                    const bool hv = dir ? hl : ht;
                    int cnt = dir ? ncol : nrow;
                    const int cl = dir ? il.ncol : il.nrow, ct = dir ? it.ncol : it.nrow;
                    int pred[8]{};
                    for (int i = 1; i < 8; ++i) {
                                                int s = 0;
                        if (hv) s = dir ? nbI.edge_right[i] : nbI.edge_down[i]; // scaled by 1024, DC weight 724
                        else break;
                        for (int j = 1; j < 8; ++j) s -= f[i * st + j * ot] * 1024;
                        pred[i] = int((int64_t(s) * 92692) >> 26);
                    }
                    {
                        int pc = 0; for (int i = 1; i < 8; ++i) pc += std::abs(pred[i]) * 2 > dq[i * st]; // expected count
                        const int s = (cc * 2 + dir) * 0x100000;
                        const int bcnt = dir ? cb.ncol : cb.nrow, ycnt = dir ? cy.ncol : cy.nrow;
                        M.ctx(0, s + n77); M.ctx(1, s + cl * 8 + ct); M.ctx(2, s + pc * 64 + cl * 8 + ct);
                        M.ctx(3, s + (bcnt * 8 + ycnt) * 16 + pc + (c == 2 ? 0x80000 : 0));
                        M.ctx(4, s + pc); M.ctx(5, s + ((dir ? nrow : 8) * 8 + pc) * 16 + qlog(n77)); M.ctx(6, s + qlog(seen) * 16 + pc);
                        M.sel_a = 44 + dir; M.sel_b = 21; M.sel_apm = 11;
                        int node = 1;
                        for (int i = 2; i >= 0; --i) node = node * 2 + M.bit(node, (cnt >> i) & 1);
                        cnt = node - 8;
                        (dir ? ncol : nrow) = cnt;
                    }
                    int lf = cnt, sum = 0;
                    for (int i = 1; i < 8 && lf > 0; ++i) {
                        const int r = i * st, k = inv[r], d = dq[r];
                        const int L = zl[k], Tt = zt[k];
                                                const int q1 = QLOG[size_t(nbr[k])];
                        const int pr = std::clamp(pred[i], -16383, 16383), ap = std::abs(pr), qp = qlog(rel(ap * 4, r));
                        const int in1 = af[r + ot] + af[i > 1 ? r - st : 0], q2 = qlog(rel(in1 * 2, r));
                        const int aB = std::abs(zb[k]), aY = std::abs(zy[k]);
                        const int pos = (cc * 2 + dir) * 8 + i;
                        const int dens = lf * 8 + (7 - i);
                        M.ctx(0, pos * 32 + qp); M.ctx(1, pos * 32 + q1);
                        M.ctx(2, pos * 64 + dens); M.ctx(3, (pos * 32 + q2) * 32 + qp);

                        M.ctx(4, (pos * 64 + n77) * 16 + std::min(qp, 15)); M.ctx(5, (pos * 32 + q2) * 32 + q1); M.ctx(6, ((pos * 64 + dens) * 16 + std::min(q1, 15)) * 8 + std::min(qlog(sum) >> 1, 7));

                        M.sel_a = 46 + std::min(qp >> 1, 7) + (cc * 8); M.sel_b = 22 + std::min(i, 7) - 1; M.sel_apm = 12 + std::min(qp >> 2, 3);
                        int a = M.magnitude(ENC ? std::abs(int(z[k])) : 0, 14, c * 64 + k);
                        if (a) {
                            const auto sg = [](int x) { return x > 0 ? 1 : x < 0 ? 2 : 0; };
                            const int sp = sg(pr), ma = std::min(a, 7), far = dir ? Tt : L;
                            M.ctx(0, ((pos * 3 + sp) * 32 + qp) * 8 + ma); M.ctx(1, pos * 27 + sg(L) * 9 + sg(Tt) * 3 + sp);
                            M.ctx(2, ((sp * 32 + qp) * 8 + ma) * 2 + cc); M.ctx(3, ((c * 3 + sg(zb[k])) * 16 + std::min(aB, 15)) * 8 + ma);
                            M.ctx(4, (pos * 3 + sg(far)) * 16 + std::min(std::abs(far), 15));
                            M.ctx(5, (pos * 9 + sg(zy[k]) * 3 + sp) * 8 + std::min(aY, 7)); M.ctx(6, (pos * 9 + sg(i > 1 ? f[r - st] : 0) * 3 + sp) * 16 + std::min(qp, 15));
                            M.sel_a = 62; M.sel_b = 30; M.sel_apm = 15;
                            if (M.bit(M.SIGN, ENC ? z[k] < 0 : 0)) a = -a;
                            --lf;
                        }
                        if constexpr (!ENC) z[k] = int16_t(a);
                        sum += std::abs(a);
                        f[r] = std::clamp(a * d, -16383, 16383);
                        af[r] = std::abs(f[r]);
                    }
                    if (lf) throw std::runtime_error("LLJ2: bad count");
                }

                // ---- DC, predicted from the pixels on both sides of the block edges
                int32_t px[64]{}; // inverse DCT without DC, scaled by 8
                {
                    int32_t t[64]{};
                    for (int v = 0; v < 8; ++v) {
                        for (int u = 0; u < 8; ++u) if (const int32_t g = f[v * 8 + u]) for (int x = 0; x < 8; ++x) t[v * 8 + x] += g * BASIS[u][x];
                    }
                    for (int i = 0; i < 64; ++i) t[i] = std::clamp((t[i] + 1024) >> 11, -32767, 32767);
                    for (int y : {0, 1, 6, 7}) for (int v = 0; v < 8; ++v) for (int x = 0; x < 8; ++x) px[y * 8 + x] += t[v * 8 + x] * BASIS[v][y];
                    for (int y = 2; y < 6; ++y) for (int x : {0, 1, 6, 7}) { int q = 0; for (int v = 0; v < 8; ++v) q += t[v * 8 + x] * BASIS[v][y]; px[y * 8 + x] = q; }
                    for (int i = 0; i < 64; ++i) px[i] = (px[i] + 2048) >> 12;
                }
                int e[16], ne = 0;
                if (ht) for (int x = 0; x < 8; ++x) e[ne++] = it.bottom[x] + (it.bottom[x] - it.bottom2[x] - px[8 + x] + px[x]) / 2 - px[x];
                if (hl) for (int y = 0; y < 8; ++y) e[ne++] = il.right[y] + (il.right[y] - il.right2[y] - px[y * 8 + 1] + px[y * 8]) / 2 - px[y * 8];
                int dcp = 0, spread = 0, dif = 0;
                const int d0 = dq[0];
                if (ne) {
                    int s = 0; for (int i = 0; i < ne; ++i) s += e[i];
                    if (ne == 16) { int a = 0; for (int i = 0; i < 8; ++i) a += e[i]; dif = std::abs(2 * a - s) / 8; }
                    for (int i = 1; i < ne; ++i) for (int j = i; j > 0 && e[j] < e[j - 1]; --j) std::swap(e[j], e[j - 1]);
                    int mid = 0; const int q = ne / 4;
                    for (int i = q; i < ne - q; ++i) mid += e[i];
                    dcp = mid / (ne - 2 * q);
                    spread = e[ne - 1 - q / 2] - e[q / 2];
                }
                const int pq = dcp >= 0 ? (dcp + d0 / 2) / d0 : -((-dcp + d0 / 2) / d0); // pixel*8 is the scale of F[0]
                const int lDC = zl[0], tDC = zt[0], cDC = zc[0];
                {
                    const int sp = std::min(qlog(spread / d0), 31), df = std::min(qlog(dif / d0), 31);
                    const int med = hl && ht ? std::max(std::min(lDC, tDC), std::min(std::max(lDC, tDC), lDC + tDC - cDC)) : hl ? lDC : tDC;
                    const int dm = std::clamp(med - pq, -200, 200), qd = std::min(qlog(std::abs(dm)), 15) * 2 + (dm < 0);
                    const int s = cc * 0x1000000 + have * 0x400000;
                    const int bd = B ? std::clamp(dcb_[size_t(by - y0) * bw + bx], -31, 31) : 0;
                    M.ctx(0, s + sp); M.ctx(1, s + sp * 32 + df); M.ctx(2, s + qd * 32 + sp); M.ctx(3, s + (bd + 32) * 32 + std::min(sp, 31) + c * 65536);
                    M.ctx(4, s + std::min(qlog(std::abs(il_dc) + std::abs(at_dc(bx))), 15) * 32 + sp); M.ctx(5, s + df * 32 + qd);
                    M.ctx(6, s + std::min(std::abs(bd), 31) * 32 + df + c * 65536);
                    M.sel_a = 63; M.sel_b = 31; M.sel_apm = 9;
                    int diff = ENC ? z[0] - pq : 0;
                    int a = M.magnitude(std::abs(diff), 17, c * 64);
                    if (a) {
                        M.ctx(0, s + qd); M.ctx(1, s + qd * 16 + std::min(a, 15)); M.ctx(2, s + (bd + 32) + c * 65536); M.ctx(3, s + (std::clamp(il_dc, -3, 3) + 3) * 8 + std::clamp(at_dc(bx), -3, 3) + 3);
                        M.ctx(4, s + ((bd + 32) * 16 + std::min(a, 15)) + c * 65536); M.ctx(5, s + sp * 64 + qd);
                        M.ctx(6, s + (std::clamp(dcp - pq * d0, -d0, d0) * 8 / d0 + 8) * 16 + std::min(a, 15));
                        M.sel_a = 63; M.sel_b = 31; M.sel_apm = 9;
                        if (M.bit(M.SIGN, ENC ? diff < 0 : 0)) a = -a;
                    }
                    if constexpr (!ENC) { diff = a; if (pq + diff < -32768 || pq + diff > 32767) throw std::runtime_error("LLJ2: bad value"); z[0] = int16_t(pq + diff); }
                    il_dc = diff;
                    if (dct_.size() < size_t(bw)) dct_.assign(size_t(bw), 0);
                    dct_[size_t(bx)] = diff;
                    if (c == 1) { if (bx == 0 && by == y0) dcb_.assign(size_t(bw) * size_t(y1 - y0), 0); dcb_[size_t(by - y0) * bw + bx] = diff; }
                }
                f[0] = std::clamp(z[0] * d0, -16383, 16383);

                // ---- remember the edges
                for (int i = 0; i < 8; ++i) me.edge_down[i] = f[i] * 724;
                for (int j = 1; j < 8; ++j) for (int i = 0; i < 8; ++i) me.edge_down[i] += (j & 1 ? -1024 : 1024) * f[j * 8 + i];
                for (int i = 0; i < 8; ++i) {
                    const int32_t* g = f + i * 8;
                    me.edge_right[i] = g[0] * 724 + (g[2] + g[4] + g[6] - g[1] - g[3] - g[5] - g[7]) * 1024;
                }
                for (int i = 0; i < 8; ++i) {
                    const auto cl = [](int x) { return int16_t(std::clamp(x, -32768, 32767)); };
                    me.bottom[i] = cl(px[56 + i] + f[0]); me.bottom2[i] = cl(px[48 + i] + f[0]);
                    me.right[i] = cl(px[i * 8 + 7] + f[0]); me.right2[i] = cl(px[i * 8 + 6] + f[0]);
                }
                me.n77 = uint8_t(n77); me.nrow = uint8_t(nrow); me.ncol = uint8_t(ncol);
                if (c < 2) counts[c][size_t(by - y0) * bw + bx] = {me.n77, me.nrow, me.ncol};
            }
            std::swap(above, cur);
            cur[0] = Info{};
            il_dc = 0;
        }
        dct_.clear();
        il_dc = 0;
    }

private:
    int il_dc = 0;
    std::vector<int> dct_;       // DC errors of the blocks above
    std::vector<int> dcb_;       // DC errors of Cb, for Cr
    int at_dc(int bx) const { return dct_.empty() ? 0 : dct_[size_t(bx)]; }
};

} // namespace codec_jpeg_ctx
