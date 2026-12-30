// Photo model of the lossless codec.
//
// Every sample is predicted by three experts: a blend of 8 fixed predictors and two adaptive linear
// filters (NLMS). They are blended by their recent errors and corrected by a context bias. The size
// of the residual is one 16-way token whose probabilities are a weighted mix of adaptive tables;
// sign and low bits follow. Entropy coder: six interleaved 32-bit rANS states over one word stream.
// All arithmetic is integer or plain IEEE single precision in a fixed order, so the AVX2 and the
// scalar build give the same bytes.
#include "codec_ll_photo.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

#define INLINE inline __attribute__((always_inline))
#define INLINE_L __attribute__((always_inline))

namespace codec_ll::photo {
namespace {

constexpr int PAD = 8;        // padding samples on both sides of a row
constexpr int NTOK = 16;      // residual size tokens
constexpr int LV = 32;        // energy levels
constexpr int NM = 4;         // probability tables per sample (the last one: channels 1 and 2 only)
constexpr int PBITS = 15;     // probability resolution
constexpr uint32_t PTOT = 1u << PBITS;
constexpr uint32_t RANS_LOW = 1u << 16;
constexpr int BLOCK_SAMPLES = 1 << 16; // the rANS states restart after at least this many samples

constexpr int TOK_BASE[NTOK + 1] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 11, 15, 19, 27, 43, 75, 139, 1163};
constexpr int TOK_BITS[NTOK] = {0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 6, 5}; // the last token has 5 more bits
constexpr int SBITS = 10;     // resolution of the sign probability
constexpr int CTX_ENERGY = 0;             // error energy, size of the earlier channels' residuals
constexpr int CTX_ENS = LV * 8;           // the same with the error of the fixed predictors
constexpr int CTX_GRAD = 2 * LV * 8;      // gradients
constexpr int CTX_SEEN = CTX_GRAD + 729;  // expected value: seen value (8 levels of trust), repeated area (8 levels)
constexpr int NCTX = CTX_SEEN + 16 * 16;

// First energy value of each level: 21 * (2^(level / 4) - 1), rounded up.
constexpr uint16_t LEVEL_START[LV] = {
    0, 4, 9, 15, 21, 29, 39, 50, 63, 79, 98, 121, 147, 179, 217, 262,
    315, 379, 455, 545, 651, 779, 930, 1110, 1323, 1578, 1880, 2240, 2667, 3176, 3781, 4096};
// Start tables by energy level: chance that the token is smaller than k, 16 bits, for a geometric law
// with mean (2^(level / 4) - 1) / 2 + 0.15. Stored, because maths libraries round differently.
alignas(32) constexpr uint16_t PRIOR[LV][16] = {
    {0, 56791, 64205, 65179, 65313, 65338, 65348, 65356, 65364, 65372, 65380, 65388, 65396, 65404, 65412, 65420},
    {0, 52475, 62794, 64828, 65235, 65321, 65344, 65355, 65364, 65372, 65380, 65388, 65396, 65404, 65412, 65420},
    {0, 48125, 60795, 64134, 65019, 65258, 65326, 65350, 65364, 65372, 65380, 65388, 65396, 65404, 65412, 65420},
    {0, 43807, 58237, 62993, 64564, 65087, 65265, 65329, 65361, 65372, 65380, 65388, 65396, 65404, 65412, 65420},
    {0, 39584, 55182, 61332, 63759, 64720, 65104, 65260, 65349, 65370, 65380, 65388, 65396, 65404, 65412, 65420},
    {0, 35512, 51721, 59121, 62501, 64048, 64759, 65087, 65308, 65360, 65379, 65388, 65396, 65404, 65412, 65420},
    {0, 31642, 47960, 56376, 60719, 62962, 64122, 64724, 65196, 65327, 65377, 65388, 65396, 65404, 65412, 65420},
    {0, 28012, 44015, 53158, 58383, 61371, 63081, 64061, 64942, 65234, 65365, 65386, 65396, 65404, 65412, 65420},
    {0, 24650, 40000, 49561, 55518, 59229, 61543, 62987, 64446, 65016, 65326, 65380, 65396, 65404, 65412, 65420},
    {0, 21570, 36021, 45702, 52189, 56537, 59452, 61407, 63592, 64577, 65220, 65356, 65395, 65404, 65412, 65420},
    {0, 18781, 32165, 41703, 48502, 53348, 56804, 59268, 62273, 63803, 64976, 65284, 65389, 65404, 65412, 65420},
    {0, 16278, 28502, 37682, 44577, 49756, 53647, 56570, 60411, 62580, 64492, 65106, 65368, 65404, 65412, 65420},
    {0, 14051, 25082, 33742, 40542, 45881, 50074, 53367, 57977, 60821, 63652, 64732, 65301, 65402, 65412, 65420},
    {0, 12085, 21937, 29968, 36515, 41853, 46205, 49753, 54999, 58487, 62341, 64047, 65135, 65394, 65412, 65420},
    {0, 10362, 19082, 26421, 32597, 37795, 42171, 45854, 51556, 55596, 60479, 62931, 64779, 65365, 65412, 65420},
    {0, 8860, 16519, 23142, 28868, 33819, 38100, 41801, 47762, 52219, 58035, 61287, 64117, 65280, 65411, 65420},
    {0, 7557, 14242, 20154, 25384, 30010, 34103, 37723, 43751, 48467, 55038, 59061, 63028, 65072, 65405, 65420},
    {0, 6433, 12234, 17464, 22181, 26435, 30271, 33730, 39655, 44473, 51570, 56262, 61411, 64644, 65384, 65420},
    {0, 5466, 10476, 15068, 19277, 23134, 26670, 29911, 35597, 40373, 47749, 52953, 59210, 63873, 65318, 65420},
    {0, 4638, 8947, 12952, 16673, 20131, 23344, 26330, 31676, 36292, 43710, 49241, 56430, 62640, 65149, 65418},
    {0, 3930, 7624, 11097, 14362, 17431, 20317, 23029, 27969, 32334, 39592, 45259, 53132, 60852, 64785, 65408},
    {0, 3327, 6484, 9482, 12328, 15030, 17595, 20029, 24527, 28580, 35516, 41148, 49425, 58471, 64106, 65374},
    {0, 2813, 5506, 8084, 10551, 12912, 15172, 17336, 21381, 25087, 31584, 37036, 45442, 55521, 62987, 65274},
    {0, 2377, 4669, 6878, 9006, 11058, 13036, 14942, 18542, 21887, 27871, 33034, 41324, 52079, 61329, 65037},
    {0, 2008, 3955, 5842, 7672, 9446, 11166, 12833, 16009, 18994, 24428, 29228, 37202, 48264, 59078, 64555},
    {0, 1695, 3347, 4956, 6523, 8051, 9539, 10989, 13770, 16410, 21285, 25676, 33187, 44217, 56244, 63703},
    {0, 1431, 2830, 4199, 5539, 6849, 8132, 9386, 11806, 14122, 18452, 22417, 29367, 40076, 52895, 62363},
    {0, 1207, 2392, 3555, 4697, 5818, 6919, 8000, 10095, 12113, 15926, 19467, 25802, 35969, 49144, 60451},
    {0, 1018, 2020, 3008, 3979, 4936, 5879, 6807, 8612, 10362, 13695, 16828, 22529, 32000, 45128, 57941},
    {0, 859, 1706, 2543, 3369, 4184, 4989, 5783, 7333, 8843, 11740, 14489, 19566, 28248, 40990, 54869},
    {0, 724, 1441, 2149, 2850, 3544, 4230, 4908, 6235, 7533, 10038, 12434, 16915, 24767, 36860, 51326},
    {0, 611, 1217, 1816, 2411, 3000, 3584, 4162, 5295, 6407, 8564, 10641, 14566, 21586, 32850, 47438},
};

struct Tables {
    uint8_t tok[1024];       // residual size -> token
    uint8_t lvl[4096];       // energy -> level
    uint8_t cr[4096];        // residual sizes of the earlier channels -> 0..7
    uint16_t rate[2][256];   // adaptation speed of the token tables, [1] for Kind::Match
    uint16_t srate[256];     // adaptation speed of the sign tables
    alignas(32) uint16_t mask[NTOK][16]; // 0xFFFF where lane > token

    Tables() {
        for (int m = 0; m < 1024; ++m) {
            int t = 0;
            while (t < 15 && m >= TOK_BASE[t + 1]) ++t;
            tok[m] = uint8_t(t);
        }
        for (int m = 0; m < 4096; ++m)
            cr[m] = uint8_t(m < 1 ? 0 : m < 2 ? 1 : m < 3 ? 2 : m < 5 ? 3 : m < 8 ? 4 : m < 13 ? 5 : m < 25 ? 6 : 7);
        for (int k = 0, l = 0; k < 4096; ++k) {
            while (l + 1 < LV && k >= LEVEL_START[l + 1]) ++l;
            lvl[k] = uint8_t(l);
        }
        for (int n = 0; n < 256; ++n) {
            for (int k = 0; k < 2; ++k)
                rate[k][n] = uint16_t(std::min(65535.0, std::max(65536.0 / (k ? 60.0 : 160.0), 65536.0 / (n + 1.6))));
            srate[n] = uint16_t(std::max(65536.0 / 128.0, 65536.0 / (n + 4.0)));
        }
        for (int t = 0; t < NTOK; ++t)
            for (int k = 0; k < 16; ++k) mask[t][k] = k > t ? 0xFFFF : 0;
    }
};
const Tables& tab() {
    static const Tables t;
    return t;
}

// ---------------------------------------------------------------- colour transforms
inline void fwd_rct(int rct, int R, int G, int B, int16_t* c) {
    int a, b, d;
    switch (rct) {
        case 0: { b = R - B; const int t = B + (b >> 1); d = G - t; a = t + (d >> 1); break; }
        case 1: a = G; b = R - G; d = B - G; break;
        case 2: a = R; b = G - R; d = B - R; break;
        case 3: a = B; b = R - B; d = G - B; break;
        case 4: a = G; b = R - G; d = B - ((R + G) >> 1); break;
        case 5: a = G; b = B - G; d = R - ((B + G) >> 1); break;
        case 6: a = R; b = G - R; d = B - ((R + G) >> 1); break;
        case 7: a = R; b = B - R; d = G - ((R + B) >> 1); break;
        case 8: a = B; b = G - B; d = R - ((B + G) >> 1); break;
        case 9: a = B; b = R - B; d = G - ((B + R) >> 1); break;
        default: a = R; b = G; d = B; break;
    }
    c[0] = int16_t(a); c[1] = int16_t(b); c[2] = int16_t(d);
}

inline void inv_rct(int rct, int a, int b, int d, int& R, int& G, int& B) {
    switch (rct) {
        case 0: { const int t = a - (d >> 1); G = d + t; B = t - (b >> 1); R = b + B; break; }
        case 1: G = a; R = b + G; B = d + G; break;
        case 2: R = a; G = b + R; B = d + R; break;
        case 3: B = a; R = b + B; G = d + B; break;
        case 4: G = a; R = b + G; B = d + ((R + G) >> 1); break;
        case 5: G = a; B = b + G; R = d + ((B + G) >> 1); break;
        case 6: R = a; G = b + R; B = d + ((R + G) >> 1); break;
        case 7: R = a; B = b + R; G = d + ((R + B) >> 1); break;
        case 8: B = a; G = b + B; R = d + ((B + G) >> 1); break;
        case 9: B = a; R = b + B; G = d + ((B + R) >> 1); break;
        default: R = a; G = b; B = d; break;
    }
}

// ---------------------------------------------------------------- entropy coder
// All ones if c. Used where a branch would often be mispredicted.
INLINE uint32_t mask_if(bool c) { return 0u - uint32_t(c); }

struct RansDec {
    uint32_t a[3]{}, b[3]{}; // token states, sign states
    const uint8_t* p;
    const uint8_t* end;     // end of the readable bytes
    std::vector<uint8_t> tail;
    size_t zeros = 0;       // padding bytes that follow the real data in `tail`

    RansDec(const uint8_t* d, size_t n) : p(d), end(d + n) {}
    // Makes sure `need` bytes can be read: near the end, continue in a zero-padded copy.
    void reserve(size_t need) {
        if (size_t(end - p) >= need || !tail.empty()) return;
        const size_t left = size_t(end - p);
        tail.assign(left + need + 64, 0);
        if (left) std::memcpy(tail.data(), p, left);
        p = tail.data();
        end = tail.data() + tail.size();
        zeros = need + 64;
    }
    bool overrun() const { return p > end - zeros; }
    bool all_read() const { return p == end - zeros; }
    static uint32_t rd16(const uint8_t* q) { return uint32_t(q[0]) | uint32_t(q[1]) << 8; }
    void start() {
        for (uint32_t* x : {&a[0], &a[1], &a[2], &b[0], &b[1], &b[2]}) {
            *x = rd16(p) | rd16(p + 2) << 16;
            p += 4;
        }
    }
    bool ends_clean() const {
        for (int c = 0; c < 3; ++c)
            if (a[c] != RANS_LOW || b[c] != RANS_LOW) return false;
        return true;
    }
    INLINE void renorm(uint32_t& x) {
        uint16_t w;
        std::memcpy(&w, p, 2);
        const uint32_t r = mask_if(x < RANS_LOW), y = (x << 16) | w;
        x ^= (x ^ y) & r;
        p += r & 2;
    }
};

struct RansEnc {
    struct Op { uint16_t start, freq; uint8_t bits, st, nraw, raw; };
    std::vector<Op> ops;
    std::vector<uint8_t> out;
    std::vector<uint16_t> words;

    // One symbol of `bits` probability bits, then nraw plain bits (bits + nraw <= 16).
    void put(int st, uint32_t start, uint32_t freq, int bits, int nraw = 0, uint32_t raw = 0) {
        ops.push_back({uint16_t(start), uint16_t(freq), uint8_t(bits), uint8_t(st), uint8_t(nraw), uint8_t(raw)});
    }
    void flush() {
        words.clear();
        uint32_t x[6];
        for (uint32_t& s : x) s = RANS_LOW;
        for (size_t i = ops.size(); i-- > 0;) {
            const Op& o = ops[i];
            uint32_t& s = x[o.st];
            const uint32_t f = o.freq;
            if (uint64_t(s) >= (uint64_t(f) << (32 - o.bits - o.nraw))) { words.push_back(uint16_t(s)); s >>= 16; }
            s = ((((s / f) << o.bits) + s % f + o.start) << o.nraw) | o.raw;
        }
        for (const uint32_t s : x) {
            for (int k = 0; k < 4; ++k) out.push_back(uint8_t(s >> (8 * k)));
        }
        for (size_t i = words.size(); i-- > 0;) {
            out.push_back(uint8_t(words[i]));
            out.push_back(uint8_t(words[i] >> 8));
        }
        ops.clear();
    }
};

// ---------------------------------------------------------------- model state
struct SignCtx { uint16_t p; uint8_t n; uint8_t pad; };
struct Seen { uint16_t key; int16_t v; }; // last value seen after the same earlier channels; low 3 bits of key: how often it held
constexpr int SEEN_BITS = 14;

struct alignas(64) Channel {
    alignas(32) uint16_t cdf[NCTX][16]; // P(token < lane) * 65536, lane 0 is always 0
    alignas(16) float mw[8][16][4];     // mixing weights by trust in the expected value and energy
    alignas(32) int16_t w1[24 + 8];     // filter 1
    alignas(32) int16_t w2[4][24 + 8];  // filter 2, one per activity class
    alignas(16) int32_t be[4][4];       // average error of the experts by activity class
    uint8_t cnt[NCTX];
    SignCtx sg[5 * LV * 32];
    Seen seen[1 << SEEN_BITS];

    void init() {
        for (int i = 0; i < NCTX; ++i) {
            for (int k = 0; k < 16; ++k) cdf[i][k] = uint16_t(k * 4096);
            cnt[i] = 0;
        }
        for (int l = 0; l < LV; ++l)
            for (int j = 0; j < 8; ++j)
                for (const int o : {CTX_ENERGY, CTX_ENS}) {
                    std::memcpy(cdf[o + l * 8 + j], PRIOR[l], 32);
                    cnt[o + l * 8 + j] = 2;
                }
        std::memset(seen, 0, sizeof(seen));
        std::memset(w1, 0, sizeof(w1));
        std::memset(w2, 0, sizeof(w2));
        // start as 0.35 N + 0.35 NE (Q13), relative to W
        w1[6] = w1[7] = 2867;
        for (auto& w : w2) w[6] = w[7] = 2867;
        for (auto& r : be)
            for (int k = 0; k < 4; ++k) r[k] = 1024;
        for (auto& s : sg) s = {32768, 0, 0};
    }
};

struct Rows {
    int W;
    size_t S;
    int first, mask;              // row y is stored at (y + first) & mask
    std::vector<int16_t> px[3];   // the last 4 rows of samples, or all rows
    std::vector<uint16_t> ens[3]; // errors of the 8 fixed predictors, this row
    std::vector<int16_t> up[3];   // per sample, from the row above: 8 error sums, then the 8 predictors without W
    std::vector<uint16_t> ex[3], exN[3]; // errors of the experts, their sums over NW, 2N, NE for the next row
    std::vector<uint16_t> ar[3];  // residual sizes of this row and the previous row
    std::vector<uint16_t> eN[3];  // 4N + 2NW + 2NE + NN of the residual sizes
    std::vector<uint16_t> aN[3];  // |N - NW| + |N - NE| + |N - NN|
    std::vector<uint16_t> gN[3];  // gradient context without its W part

    Rows(int w, int h, bool all) : W(w), S(size_t(w) + 2 * PAD), first(all ? 4 : 0), mask(all ? -1 : 3) {
        for (int c = 0; c < 3; ++c) {
            px[c].assign((all ? size_t(h) + 4 : 4) * S, 0);
            ens[c].assign(8 * S, 0); up[c].assign(16 * S, 0);
            ex[c].assign(4 * S, 0); exN[c].assign(4 * S, 0);
            ar[c].assign(2 * S, 0);
            eN[c].assign(S, 0); aN[c].assign(S, 0); gN[c].assign(S, 40 * 9 + 4);
        }
    }
    int16_t* row(int c, int y) { return px[c].data() + size_t((y + first) & mask) * S + PAD; }
    uint16_t* res(int c, int y) { return ar[c].data() + size_t(y & 1) * S + PAD; }

    // Prepares the values the next row takes from row y.
    template <bool FAST>
    void finish(int c, int y) {
        int16_t* r = row(c, y);
        const int16_t* n = row(c, y - 1);
        r[-1] = r[0];
        for (int k = 0; k < PAD; ++k) r[W + k] = r[W - 1];
        auto pad = [&](std::vector<uint16_t>& e, int L) {
            uint16_t* a = e.data() + size_t(PAD) * L;
            for (int k = 0; k < L; ++k) { a[k - L] = a[k]; a[size_t(W) * L + k] = a[size_t(W - 1) * L + k]; }
            return a;
        };
        const uint16_t* e = pad(ens[c], 8);
        int16_t* u = up[c].data() + PAD * 16;
        for (int x = 0; !FAST && x < W; ++x, e += 8, u += 16) {
            for (int k = 0; k < 8; ++k) u[k] = int16_t(2 * e[k] + e[k - 8] + e[k + 8]);
            const int N = r[x], NW = r[x - 1], NE = r[x + 1];
            u[8] = int16_t(8 * N); u[9] = 0; u[10] = int16_t(4 * NE); u[11] = int16_t(8 * (N - NW));
            u[12] = 0; u[13] = int16_t(8 * (NE - N)); u[14] = int16_t(12 * N - 4 * n[x]); u[15] = 0;
        }
        const uint16_t* a4 = pad(ex[c], 4);
        uint16_t* o4 = exN[c].data() + size_t(PAD) * 4;
        for (ptrdiff_t i = 0; i < ptrdiff_t(W) * 4; ++i) o4[i] = uint16_t(2 * a4[i] + a4[i - 4] + a4[i + 4]);
        uint16_t* a = res(c, y);
        const uint16_t* b = res(c, y + 1); // still the row above y
        a[-1] = 0; a[W] = a[W - 1];
        uint16_t *en = eN[c].data() + PAD, *an = aN[c].data() + PAD, *gn = gN[c].data() + PAD;
        for (int x = 0; x < W; ++x) en[x] = uint16_t(4 * a[x] + 2 * (a[x - 1] + a[x + 1]) + b[x]);
        for (int x = 0; x < W; ++x) {
            const int p = r[x + 1] - r[x], q = r[x] - r[x - 1], s = r[x] - n[x];
            an[x] = uint16_t((p < 0 ? -p : p) + (q < 0 ? -q : q) + (s < 0 ? -s : s));
            gn[x] = uint16_t((quant(p) + 4) * 81 + (quant(q) + 4) * 9 + 4);
        }
    }
    static inline int quant(int d) { // gradient -> -4..4
        return (d > 0) + (d > 2) + (d > 6) + (d > 20) - (d < 0) - (d < -2) - (d < -6) - (d < -20);
    }
};

inline int iabs(int v) { return v < 0 ? -v : v; }

inline float hsum8(const float* v) {
    return ((v[0] + v[4]) + (v[2] + v[6])) + ((v[1] + v[5]) + (v[3] + v[7]));
}
#if defined(__AVX2__)
inline float hsum(__m256 v) {
    const __m128 a = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    const __m128 b = _mm_add_ps(a, _mm_movehl_ps(a, a));
    return _mm_cvtss_f32(_mm_add_ss(b, _mm_movehdup_ps(b)));
}
#endif

// ---------------------------------------------------------------- one stripe
// FAST: the median predictor and one filter, fewer tables.
template <bool ENC, Kind KIND>
struct Stripe {
    static constexpr bool FAST = KIND == Kind::Fast, MATCH = KIND == Kind::Match;
    // Does channel CH use probability table k?
    template <int CH>
    static constexpr bool uses(int k) { return k == 1 ? !FAST : k == 3 ? (CH == 2 || (CH == 1 && !FAST) || MATCH) : true; }
    template <int CH>
    static constexpr int count() { return int(uses<CH>(0)) + int(uses<CH>(1)) + int(uses<CH>(2)) + int(uses<CH>(3)); }

    const Tables& T = tab();
    std::unique_ptr<Channel[]> C{new Channel[3]};
    Rows R;
    RansDec* D = nullptr;
    RansEnc* E = nullptr;
    uint64_t hist[3]{};   // last 4 samples of the row, newest in the top lane

    // Repeated areas: a position whose surroundings were the same as those of the current sample.
    // It is followed along the row until it stops predicting well.
    struct Follow { uint32_t pos; int run; }; // pos 0: none; run: samples predicted right so far
    std::vector<uint32_t> last;               // surroundings -> position
    int last_shift = 0;
    Follow fol[3]{};                          // for x of channels 0, 1, 2
    int run[3]{};

    Stripe(int W, int H) : R(W, H, MATCH) {
        if (MATCH) {
            int b = 12;
            while (b < 20 && (size_t(1) << b) < size_t(W) * size_t(H)) ++b;
            last.assign(size_t(1) << b, 0);
            last_shift = 64 - b;
        }
        init<0>(); init<1>(); init<2>();
    }
    template <int CH>
    void init() {
        C[CH].init();
        for (auto& g : C[CH].mw)
            for (auto& r : g)
                for (int k = 0; k < NM; ++k) r[k] = uses<CH>(k) ? 1.0f / float(count<CH>()) : 0.0f;
    }

    struct RowPtr {
        int16_t *r0, *r1, *r2, *r3;
        uint16_t *ens, *ex, *exN, *res, *eN, *aN, *gN;
        int16_t* up;
    };
    RowPtr rp[3];

    void begin_row(int y) {
        for (int c = 0; c < 3; ++c) {
            RowPtr& p = rp[c];
            p.r0 = R.row(c, y); p.r1 = R.row(c, y - 1); p.r2 = R.row(c, y - 2); p.r3 = R.row(c, y - 3);
            for (int k = 1; k <= PAD; ++k) p.r0[-k] = p.r1[0];
            hist[c] = uint64_t(uint16_t(p.r1[0])) * 0x0001000100010001ULL;
            p.ens = R.ens[c].data() + PAD * 8; p.up = R.up[c].data() + PAD * 16;
            p.ex = R.ex[c].data() + PAD * 4; p.exN = R.exN[c].data() + PAD * 4;
            for (int k = 0; k < 8; ++k) p.ens[k - 8] = uint16_t(p.up[k]) >> 2;
            for (int k = 0; k < 4; ++k) p.ex[k - 4] = p.exN[k] >> 2;
            p.res = R.res(c, y);
            p.res[-1] = p.res[-2] = 0;
            p.eN = R.eN[c].data() + PAD;
            p.aN = R.aN[c].data() + PAD;
            p.gN = R.gN[c].data() + PAD;
        }
    }
    void end_row(int y) {
        for (int c = 0; c < 3; ++c) R.template finish<FAST>(c, y);
    }

    // Work values of one sample. A pixel loop step codes channel 0 at x + 2, channel 1 at x + 1 and
    // channel 2 at x. These three do not depend on each other, so their phases run interleaved.
    struct Tmp {
        int x, Wv, p8, pr, fr, ps, lo, hi, ln, ab, L0, v, t, cc;
        int trust, tc, cd; // seen value: 0 = none, its token, its distance to the prediction
        bool flip;
        uint32_t key;
        uint64_t h;
        uint16_t* cdf[NM];
        uint8_t* cnt[NM];
        float* mw;
        Seen* sn;
        int16_t *w1, *w2;
#if defined(__AVX2__)
        __m128i vP, dB, ex; // predictors * 8, taps of the earlier channels, experts * 8
        __m256i dA;
#else
        int16_t P[8], dx[24];
        int ex[4];
#endif
    };

    // Phase 1: fixed predictors (weighted by 1 / error^2 around the sample) and local activity.
    template <int CH>
    INLINE void phase1(Tmp& z, int x) {
        const RowPtr& p = rp[CH];
        const uint64_t h = hist[CH];
        z.h = h; z.x = x;
        const int Wv = int16_t(h >> 48), WW = int16_t(h >> 32);
        const int N = p.r1[x], NW = p.r1[x - 1], NE = p.r1[x + 1];
        z.Wv = Wv;
        const int mx = std::max(N, Wv), mn = std::min(N, Wv);
        const int med = std::max(mn, std::min(mx, N + Wv - NW));
        const int gi = p.gN[x] + Rows::quant(NW - Wv);
        z.flip = gi < 364;
        const int fm = int(mask_if(z.flip));
        z.cc = (gi ^ fm) + (729 & fm); // 728 - gi if flipped
        if constexpr (FAST) {
            z.ps = 8 * med;
            z.ab = 0;
            return;
        }
        const int16_t* up = p.up + size_t(x) * 16;
        const uint16_t* ens = p.ens + size_t(x) * 8;
        int ps;
#if defined(__AVX2__)
        const __m128i eW = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ens - 8));
        const __m128i e = _mm_add_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(up)), _mm_add_epi16(eW, eW));
        // lanes of W: 8 W, 4 W, 8 W, 8 med, 8 W, 12 W - 4 WW
        const __m128i vW = _mm_mullo_epi16(_mm_set1_epi16(int16_t(Wv)), _mm_setr_epi16(0, 8, 4, 8, 0, 8, 0, 12));
        const __m128i vM = _mm_slli_epi64(_mm_cvtsi32_si128((8 * med) & 0xFFFF), 0);
        z.vP = _mm_add_epi16(_mm_add_epi16(_mm_loadu_si128(reinterpret_cast<const __m128i*>(up + 8)), vW),
                             _mm_unpacklo_epi64(_mm_setzero_si128(), _mm_insert_epi16(vM, -4 * WW, 3)));
        const __m256 f = _mm256_add_ps(_mm256_cvtepi32_ps(_mm256_cvtepu16_epi32(e)), _mm256_set1_ps(1.0f));
        const __m256 w = _mm256_div_ps(_mm256_set1_ps(1.0f), _mm256_mul_ps(f, f));
        const __m256 n = _mm256_mul_ps(w, _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(z.vP)));
        ps = _mm_cvtss_si32(_mm_set_ss(hsum(n) / hsum(w)));
#else
        const int add[8] = {0, 8 * Wv, 4 * Wv, 8 * Wv, 8 * med, 8 * Wv, 0, 12 * Wv - 4 * WW};
        float w[8], n[8];
        for (int k = 0; k < 8; ++k) {
            z.P[k] = int16_t(up[8 + k] + add[k]);
            const float f = float(int(uint16_t(up[k])) + 2 * int(ens[k - 8])) + 1.0f;
            w[k] = 1.0f / (f * f);
            n[k] = w[k] * float(z.P[k]);
        }
        ps = int(std::lrintf(hsum8(n) / hsum8(w)));
#endif
        z.lo = 8 * std::min(mn, NE); z.hi = 8 * std::max(mx, NE);
        z.ps = std::max(z.lo, std::min(z.hi, ps));

        const int act = iabs(Wv - WW) + iabs(Wv - NW) + iabs(N - Wv) + p.aN[x];
        z.ab = (act >= 10) + (act >= 28) + (act >= 68);
    }

    // Phase 2: adaptive filters on differences to W.
    template <int CH>
    INLINE void phase2(Tmp& z, const uint64_t* hs) {
        Channel& H = C[CH];
        const RowPtr& p = rp[CH];
        const int x = z.x;
        z.w1 = H.w1;
        z.w2 = H.w2[z.ab];
        const uint64_t own = (z.h & 0xFFFFFFFFFFFFULL) | uint64_t(uint16_t(p.r1[x + 2])) << 48;
        // earlier channels: the sample at x in the top lane, the one before below it
        const uint64_t hc1 = CH == 1 ? hs[0] : hs[1], hc0 = hs[0] << (CH == 2 ? 16 : 0);
#if defined(__AVX2__)
        auto q64 = [](const int16_t* a) { return _mm_loadl_epi64(reinterpret_cast<const __m128i*>(a)); };
        const __m128i d0 = _mm_unpacklo_epi64(_mm_cvtsi64_si128(int64_t(own)), q64(p.r1 + x - 2));
        const __m128i d1 = _mm_unpacklo_epi64(q64(p.r2 + x - 2), q64(p.r3 + x - 1));
        const __m256i dA = _mm256_sub_epi16(_mm256_inserti128_si256(_mm256_castsi128_si256(d0), d1, 1), _mm256_set1_epi16(int16_t(z.Wv)));
        __m128i dB = _mm_setzero_si128();
        auto cross = [&](int c, uint64_t hc) {
            const __m128i q = _mm_insert_epi16(q64(rp[c].r1 + x - 1), int(hc >> 48), 3);
            return _mm_sub_epi16(q, _mm_set1_epi16(int16_t(hc >> 32)));
        };
        if constexpr (CH == 1) dB = _mm_move_epi64(cross(0, hc1));
        if constexpr (CH == 2) dB = _mm_unpacklo_epi64(cross(1, hc1), cross(0, hc0));
        auto dot = [&](const int16_t* w) {
            const __m256i a = _mm256_madd_epi16(_mm256_load_si256(reinterpret_cast<const __m256i*>(w)), dA);
            __m128i b = _mm_add_epi32(_mm256_castsi256_si128(a), _mm256_extracti128_si256(a, 1));
            if constexpr (CH > 0) b = _mm_add_epi32(b, _mm_madd_epi16(_mm_load_si128(reinterpret_cast<const __m128i*>(w + 16)), dB));
            return b;
        };
        const __m256i q = _mm256_madd_epi16(dA, dA);
        __m128i n = _mm_add_epi32(_mm256_castsi256_si128(q), _mm256_extracti128_si256(q, 1));
        if constexpr (CH > 0) n = _mm_add_epi32(n, _mm_madd_epi16(dB, dB));
        // t = {n, dot 1, dot 2, 0}
        const __m128i t = _mm_hadd_epi32(_mm_hadd_epi32(n, dot(z.w1)), FAST ? _mm_setzero_si128() : _mm_hadd_epi32(dot(z.w2), _mm_setzero_si128()));
        z.ln = _mm_cvtsi128_si32(t);
        const __m128i pq = _mm_add_epi32(_mm_srai_epi32(_mm_add_epi32(t, _mm_set1_epi32(512)), 10), _mm_set1_epi32(8 * z.Wv));
        z.ex = _mm_insert_epi32(_mm_max_epi32(_mm_set1_epi32(-4096), _mm_min_epi32(_mm_set1_epi32(4088), pq)), z.ps, 0);
        z.dA = dA; z.dB = dB;
#else
        for (int k = 0; k < 4; ++k) {
            z.dx[k] = int16_t(int16_t(own >> (16 * k)) - z.Wv);
            z.dx[4 + k] = int16_t(p.r1[x - 2 + k] - z.Wv);
            z.dx[8 + k] = int16_t(p.r2[x - 2 + k] - z.Wv);
            z.dx[12 + k] = int16_t(p.r3[x - 1 + k] - z.Wv);
            z.dx[16 + k] = z.dx[20 + k] = 0;
        }
        auto cross = [&](int c, uint64_t hc, int16_t* d) {
            const int w = int16_t(hc >> 32);
            for (int k = 0; k < 3; ++k) d[k] = int16_t(rp[c].r1[x - 1 + k] - w);
            d[3] = int16_t(int16_t(hc >> 48) - w);
        };
        if constexpr (CH == 1) cross(0, hc1, z.dx + 16);
        if constexpr (CH == 2) { cross(1, hc1, z.dx + 16); cross(0, hc0, z.dx + 20); }
        int s1 = 0, s2 = 0;
        z.ln = 0;
        for (int k = 0; k < 24; ++k) {
            s1 += int(z.w1[k]) * z.dx[k]; s2 += int(z.w2[k]) * z.dx[k]; z.ln += int(z.dx[k]) * z.dx[k];
        }
        z.ex[0] = z.ps;
        z.ex[1] = std::max(-4096, std::min(4088, 8 * z.Wv + ((s1 + 512) >> 10)));
        z.ex[2] = std::max(-4096, std::min(4088, 8 * z.Wv + ((s2 + 512) >> 10)));
        z.ex[3] = 0;
#endif
    }

    // Phase 3: blend the experts by recent errors^-4, then the coding contexts.
    template <int CH>
    INLINE void phase3(Tmp& z) {
        Channel& H = C[CH];
        const RowPtr& p = rp[CH];
        const int x = z.x;
        const uint16_t* exN = p.exN + size_t(x) * 4;
        const uint16_t* ex = p.ex + size_t(x) * 4;
        const int32_t* be = H.be[z.ab];
        int l0, l1, p8;
#if defined(__AVX2__)
        const __m128i eW = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(ex - 4));
        const __m128i l = _mm_cvtepu16_epi32(_mm_add_epi16(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(exN)), _mm_add_epi16(eW, eW)));
        l0 = _mm_cvtsi128_si32(l); l1 = _mm_extract_epi32(l, 1);
        const __m128i b = _mm_load_si128(reinterpret_cast<const __m128i*>(be));
        const __m128i m = _mm_add_epi32(_mm_sub_epi32(_mm_slli_epi32(_mm_add_epi32(b, l), 3), b), _mm_set1_epi32(213));
        __m128 g = _mm_mul_ps(_mm_cvtepi32_ps(m), _mm_set1_ps(0.001f));
        g = _mm_mul_ps(g, g);
        g = _mm_mul_ps(g, g);
        const __m128 w = FAST ? _mm_blend_ps(_mm_shuffle_ps(g, g, _MM_SHUFFLE(0, 0, 0, 1)), _mm_setzero_ps(), 12)
                              : _mm_mul_ps(_mm_shuffle_ps(g, g, _MM_SHUFFLE(3, 0, 0, 1)), _mm_shuffle_ps(g, g, _MM_SHUFFLE(3, 1, 2, 2)));

        const __m128 n = _mm_mul_ps(w, _mm_cvtepi32_ps(z.ex));
        auto sum3 = [](__m128 a) { return _mm_add_ss(_mm_add_ss(a, _mm_movehdup_ps(a)), _mm_movehl_ps(a, a)); };
        p8 = _mm_cvtss_si32(_mm_div_ss(sum3(n), sum3(w)));
#else
        float g[3];
        int le[3];
        for (int k = 0; k < 3; ++k) {
            le[k] = exN[k] + 2 * ex[k - 4];
            const float f = float(be[k] * 7 + le[k] * 8 + 213) * 0.001f;
            g[k] = (f * f) * (f * f);
        }
        l0 = le[0]; l1 = le[1];
        const float w0 = FAST ? g[1] : g[1] * g[2], w1 = FAST ? g[0] : g[0] * g[2], w2 = FAST ? 0.0f : g[0] * g[1];
        p8 = int(std::lrintf(((w0 * float(z.ex[0]) + w1 * float(z.ex[1])) + w2 * float(z.ex[2])) / ((w0 + w1) + w2)));
#endif
        if constexpr (CH == 0 && !FAST) p8 = std::max(z.lo - 128, std::min(z.hi + 128, p8));
        z.pr = (p8 + 4) >> 3;
        z.fr = p8 - 8 * z.pr + 4; // 0..7

        int cr = 0;
        if constexpr (CH == 1) cr = T.cr[rp[0].res[x]];
        if constexpr (CH == 2) cr = T.cr[(rp[0].res[x] + 2 * rp[1].res[x] + 1) >> 1];
        const int en = p.eN[x] + 4 * p.res[x - 1] + p.res[x - 2];
        z.L0 = T.lvl[std::min(4095, (en * 24 + l1 * 7) >> 4)];
        const int L1 = FAST ? 0 : T.lvl[std::min(4095, (l0 * 7) >> 3)];
        z.trust = z.tc = z.cd = 0;
        if constexpr (CH > 0 && uses<CH>(3)) {
            const uint32_t k = uint32_t(uint16_t(rp[0].r0[x])) * 512u + (CH == 1 ? uint32_t((z.pr + 512) >> 2) : uint32_t(rp[1].r0[x] + 256));
            const uint32_t hsh = k * 2654435761u;
            z.sn = &H.seen[hsh >> (32 - SEEN_BITS)];
            z.key = (hsh >> 3) & 0xFFF8;
            const Seen s = *z.sn;
            z.trust = int(s.key & 7 & mask_if((s.key & 0xFFF8u) == z.key));
            z.cd = (s.v - z.pr) & int(mask_if(z.trust != 0));
            z.tc = T.tok[iabs(z.cd)];
        }
        if constexpr (MATCH) {
            find<CH>(z);
            const Follow f = fol[CH];
            const bool same = CH == 0 || rp[0].r0[x] == R.px[0][f.pos]; // channel 0 agrees here
            const int n = std::min(run[CH], f.run + 1);
            if (f.pos && same && (n >= 2 || z.trust < 3)) {
                z.trust = 8 + (n < 4 ? n : n < 8 ? 4 : n < 16 ? 5 : n < 32 ? 6 : 7);
                z.cd = R.px[CH][f.pos] - z.pr;
                z.tc = T.tok[iabs(z.cd)];
            }
        }
        const int ci[NM] = {CTX_ENERGY + z.L0 * 8 + cr, CTX_ENS + L1 * 8 + cr, CTX_GRAD + z.cc, CTX_SEEN + z.trust * 16 + z.tc};
        for (int k = 0; k < NM; ++k) { z.cdf[k] = H.cdf[ci[k]]; z.cnt[k] = &H.cnt[ci[k]]; }
        z.mw = H.mw[z.trust < 8 ? std::min(3, (z.trust + 1) >> 1) : z.trust >> 1][z.L0 >> 1];
    }

    // Match: moves on to the position for sample z.x of channel CH.
    template <int CH>
    INLINE void find(const Tmp& z) {
        if constexpr (CH == 0) {
            // channels 1 and 2 are one and two samples behind
            fol[2] = fol[1]; fol[1] = fol[0];
            const int x = z.x;
            const size_t S = R.S;
            uint64_t a, b;
            std::memcpy(&a, rp[0].r1 + x - 1, 8);
            b = uint64_t(uint16_t(rp[1].r1[x])) | uint64_t(uint16_t(rp[2].r1[x])) << 16 | (z.h >> 32) << 32;
            const uint64_t k = (((a << 16) * 0x9E3779B97F4A7C15ULL) ^ (b + uint64_t(uint16_t(rp[0].r2[x])) * 0x10001)) * 0xD6E8FEB86659FD93ULL;
            uint32_t& e = last[size_t((k ^ (k >> 29)) * 0x9E3779B97F4A7C15ULL >> last_shift)];
            Follow& f = fol[0];
            if (f.pos) ++f.pos;
            if (f.pos && (f.pos % S == PAD + size_t(R.W) || run[0] == 0)) f.pos = 0;
            if (!f.pos && e) { f.pos = e; run[0] = run[1] = run[2] = 1; }
            f.run = run[0];
            e = uint32_t(size_t(rp[0].r0 - R.px[0].data()) + size_t(x));
        }
    }
    template <int CH>
    INLINE void follow(const Tmp& z) {
        const uint32_t q = fol[CH].pos;
        run[CH] = q && R.px[CH][q] == z.v ? std::min(run[CH] + 1, 255) : 0;
    }

    // Phase 4: the token.
    template <int CH>
    INLINE void phase4(Tmp& z) {
        alignas(32) uint16_t mix[16];
#if defined(__AVX2__)
        const __m128i wi = _mm_cvttps_epi32(_mm_mul_ps(_mm_load_ps(z.mw), _mm_set1_ps(65000.0f)));
        auto term = [&](int k, __m128i w) INLINE_L {
            return _mm256_mulhi_epu16(_mm256_load_si256(reinterpret_cast<const __m256i*>(z.cdf[k])), _mm256_broadcastw_epi16(w));
        };
        __m256i a = _mm256_add_epi16(term(0, wi), term(2, _mm_unpackhi_epi64(wi, wi)));
        if constexpr (uses<CH>(1)) a = _mm256_add_epi16(a, term(1, _mm_srli_si128(wi, 4)));
        if constexpr (uses<CH>(3)) a = _mm256_add_epi16(a, term(3, _mm_srli_si128(wi, 12)));
        a = _mm256_srli_epi16(a, 1);
        a = _mm256_add_epi16(a, _mm256_setr_epi16(0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60));
        _mm256_store_si256(reinterpret_cast<__m256i*>(mix), a);
#else
        uint32_t w16[NM];
        for (int k = 0; k < NM; ++k) w16[k] = uint32_t(int(z.mw[k] * 65000.0f)); // 0 for unused tables
        for (int k = 0; k < 16; ++k) {
            uint32_t a = 0;
            for (int i = 0; i < NM; ++i) a += (uint32_t(z.cdf[i][k]) * w16[i]) >> 16;
            mix[k] = uint16_t((a >> 1) + 4u * uint32_t(k));
        }
#endif
        if constexpr (ENC) z.t = T.tok[iabs(z.v - z.pr)];
        else {
            const uint32_t slot = D->a[CH] & (PTOT - 1);
#if defined(__AVX2__)
            const uint32_t gt = uint32_t(_mm256_movemask_epi8(_mm256_cmpgt_epi16(a, _mm256_set1_epi16(int16_t(slot)))));
            z.t = (__builtin_popcount(~gt) >> 1) - 1;
#else
            int t = 15;
            while (mix[t] > slot) --t;
            z.t = t;
#endif
        }
        const uint32_t st = mix[z.t], fq = (uint32_t(mix[(z.t + 1) & 15]) - st) & (PTOT - 1); // the end of token 15 wraps to 0
        if constexpr (ENC) E->put(CH, st, fq, PBITS);
        else {
            uint32_t s = D->a[CH];
            s = fq * (s >> PBITS) + (s & (PTOT - 1)) - st;
            D->renorm(s);
            D->a[CH] = s;
        }
    }

    // Phase 5: sign (none for a zero residual) and low bits.
    template <int CH>
    INLINE void phase5(Tmp& z) {
        constexpr uint32_t ONE = 1u << SBITS;
        const int t = z.t, eb = TOK_BITS[t];
        const int cs = (2 - int(z.cd < 0) + 2 * int(z.trust >= 8)) & int(mask_if((z.trust != 0) & (z.tc == t)));
        SignCtx& sc = C[CH].sg[cs * LV * 32 + (z.L0 * 16 + z.fr * 2 + int(z.flip)) * 2 + int(t == 1)];
        const uint32_t nz = mask_if(t != 0);
        const uint32_t pn = std::max(20u, std::min(ONE - 20u, uint32_t(sc.p) >> (16 - SBITS))) & nz; // P(negative)
        uint32_t neg; // all ones for a negative residual
        int m;
        if constexpr (ENC) {
            const int r = z.v - z.pr;
            m = iabs(r);
            neg = mask_if(r < 0);
            const uint32_t raw = uint32_t(m - TOK_BASE[t]);
            if (t) E->put(3 + CH, neg ? 0 : pn, neg ? pn : ONE - pn, SBITS, eb, raw & ((1u << eb) - 1));
            if (t == 15) E->put(3 + CH, raw >> 5, 1, 5);
        } else {
            uint32_t b = D->b[CH];
            m = TOK_BASE[t] + int(b & ((1u << eb) - 1));
            b >>= eb;
            const uint32_t slot = b & (ONE - 1);
            neg = mask_if(slot < pn);
            b = ((pn & neg) | ((ONE - pn) & ~neg)) * (b >> SBITS) + slot - (pn & ~neg); // unchanged if pn = 0
            D->renorm(b);
            if (__builtin_expect(t == 15, 0)) {
                m += int(b & 31) << 5;
                b >>= 5;
                D->renorm(b);
            }
            D->b[CH] = b;
            z.v = std::max(-256, std::min(255, z.pr + ((m ^ int(neg)) - int(neg)))); // damaged data must stay in range
        }
        const uint32_t rt = T.srate[sc.n] & nz;
        const int tg = int(neg & 65535);
        sc.p = uint16_t(int(sc.p) + (((tg - int(sc.p)) * int(rt)) >> 16));
        sc.n = uint8_t(sc.n + int((sc.n < 255) & (t != 0)));

        if constexpr (CH > 0 && uses<CH>(3)) {
            const int n = 1 + (std::min(6, z.trust) & int(mask_if(z.sn->v == z.v)));
            z.sn->key = uint16_t(z.key | uint32_t(n));
            if ((z.trust < 3) | (z.sn->v == z.v)) z.sn->v = int16_t(z.v);
        }
        if constexpr (MATCH) follow<CH>(z);
        rp[CH].res[z.x] = uint16_t(m);
        rp[CH].r0[z.x] = int16_t(z.v);
        hist[CH] = (z.h >> 16) | uint64_t(uint16_t(z.v)) << 48;
    }

    // Phase 6: update the token tables and mixing weights.
    template <int CH>
    INLINE void phase6(Tmp& z) {
        const int t = z.t, t1 = (t + 1) & 15;
        constexpr float ETA = 0.02f, EPS = 0.01f, FL = ETA * EPS / float(count<CH>());
        float* mw = z.mw;
        auto pi = [&](int k) { return uses<CH>(k) ? int(uint16_t(z.cdf[k][t1] - z.cdf[k][t])) : 0; };
#if defined(__AVX2__)
        const __m128 wf = _mm_load_ps(mw);
        const __m128 q = _mm_mul_ps(wf, _mm_cvtepi32_ps(_mm_setr_epi32(pi(0), pi(1), pi(2), pi(3))));
        __m128 qs = _mm_add_ps(q, _mm_movehl_ps(q, q));
        qs = _mm_add_ss(qs, _mm_movehdup_ps(qs));
        const float s = ETA * (1.0f - EPS) / (_mm_cvtss_f32(qs) + 0.01f);
        _mm_store_ps(mw, _mm_add_ps(_mm_add_ps(_mm_mul_ps(wf, _mm_set1_ps(1.0f - ETA)), _mm_mul_ps(q, _mm_set1_ps(s))), _mm_setr_ps(FL, uses<CH>(1) ? FL : 0.0f, FL, uses<CH>(3) ? FL : 0.0f)));
        const __m256i mk = _mm256_load_si256(reinterpret_cast<const __m256i*>(T.mask[t]));
        const __m256i nm = _mm256_xor_si256(mk, _mm256_set1_epi16(-1));
        for (int k = 0; k < NM; ++k) {
            if (!uses<CH>(k)) continue;
            __m256i* cp = reinterpret_cast<__m256i*>(z.cdf[k]);
            const int n = *z.cnt[k];
            const __m256i c = _mm256_load_si256(cp);
            const __m256i d = _mm256_mulhi_epu16(_mm256_xor_si256(c, mk), _mm256_set1_epi16(int16_t(T.rate[MATCH][n])));
            _mm256_store_si256(cp, _mm256_add_epi16(c, _mm256_sub_epi16(_mm256_xor_si256(d, nm), nm)));
            *z.cnt[k] = uint8_t(n + (n < 255));
        }
#else
        float q[4]{};
        for (int k = 0; k < NM; ++k) q[k] = mw[k] * float(pi(k));
        const float s = ETA * (1.0f - EPS) / (((q[0] + q[2]) + (q[1] + q[3])) + 0.01f);
        for (int k = 0; k < NM; ++k) mw[k] = (mw[k] * (1.0f - ETA) + q[k] * s) + (uses<CH>(k) ? FL : 0.0f);
        for (int k = 0; k < NM; ++k) {
            if (!uses<CH>(k)) continue;
            uint16_t* c = z.cdf[k];
            const int n = *z.cnt[k];
            const uint32_t rt = T.rate[MATCH][n];
            for (int j = 0; j < 16; ++j) {
                if (j > t) c[j] = uint16_t(c[j] + (((65535u - c[j]) * rt) >> 16));
                else c[j] = uint16_t(c[j] - ((uint32_t(c[j]) * rt) >> 16));
            }
            *z.cnt[k] = uint8_t(n + (n < 255));
        }
#endif
    }

    // Phase 7: update the predictors.
    template <int CH>
    INLINE void phase7(Tmp& z) {
        Channel& H = C[CH];
        const RowPtr& p = rp[CH];
        const int v8 = 8 * z.v;
        const float nrm = 80000.0f / float(z.ln + 16);
        uint16_t* ens = p.ens + size_t(z.x) * 8;
        uint16_t* ex = p.ex + size_t(z.x) * 4;
        int32_t* be = H.be[z.ab];
#if defined(__AVX2__)
        if constexpr (!FAST) _mm_storeu_si128(reinterpret_cast<__m128i*>(ens), _mm_abs_epi16(_mm_sub_epi16(_mm_set1_epi16(int16_t(v8)), z.vP)));
        const __m128i e = _mm_sub_epi32(_mm_set1_epi32(v8), z.ex), ea = _mm_abs_epi32(e);
        _mm_storel_epi64(reinterpret_cast<__m128i*>(ex), _mm_packus_epi32(ea, ea));
        const __m128i b = _mm_load_si128(reinterpret_cast<const __m128i*>(be));
        _mm_store_si128(reinterpret_cast<__m128i*>(be), _mm_add_epi32(b, _mm_srai_epi32(_mm_sub_epi32(_mm_slli_epi32(ea, 4), b), 5)));
        const __m128 gf = _mm_max_ps(_mm_set1_ps(-32000.0f), _mm_min_ps(_mm_set1_ps(32000.0f), _mm_mul_ps(_mm_cvtepi32_ps(e), _mm_set1_ps(nrm))));
        const __m128i g = _mm_cvtps_epi32(gf);
        const __m256i sA = _mm256_slli_epi16(z.dA, 5);
        const __m128i sB = _mm_slli_epi16(z.dB, 5);
        auto upd = [&](int16_t* w, __m256i s) {
            __m256i* a = reinterpret_cast<__m256i*>(w);
            _mm256_store_si256(a, _mm256_adds_epi16(_mm256_load_si256(a), _mm256_mulhrs_epi16(sA, s)));
            if constexpr (CH > 0) {
                __m128i* b8 = reinterpret_cast<__m128i*>(w + 16);
                _mm_store_si128(b8, _mm_adds_epi16(_mm_load_si128(b8), _mm_mulhrs_epi16(sB, _mm256_castsi256_si128(s))));
            }
        };
        upd(z.w1, _mm256_broadcastw_epi16(_mm_srli_si128(g, 4)));
        if constexpr (!FAST) upd(z.w2, _mm256_broadcastw_epi16(_mm_srai_epi32(_mm_unpackhi_epi64(g, g), 1)));
#else
        for (int k = 0; !FAST && k < 8; ++k) ens[k] = uint16_t(iabs(int16_t(v8 - z.P[k])));
        int g[4];
        for (int k = 0; k < 4; ++k) {
            const int e = v8 - z.ex[k];
            ex[k] = uint16_t(iabs(e));
            be[k] += (iabs(e) * 16 - be[k]) >> 5;
            g[k] = int(std::lrintf(std::max(-32000.0f, std::min(32000.0f, float(e) * nrm))));
        }
        auto upd = [&](int16_t* w, int s) {
            for (int k = 0; k < 24; ++k) {
                const int d = (((int(int16_t(z.dx[k] * 32)) * s) >> 14) + 1) >> 1;
                w[k] = int16_t(std::max(-32768, std::min(32767, int(w[k]) + d)));
            }
        };
        upd(z.w1, g[1]);
        if constexpr (!FAST) upd(z.w2, g[2] >> 1);
#endif
    }

    // One step of the pixel loop. ALL: the three channels are inside the row.
    template <bool ALL>
    INLINE void step(int i, int W) {
        const bool on0 = ALL || i + 2 < W, on1 = ALL || (i >= -1 && i + 1 < W), on2 = ALL || i >= 0;
        const uint64_t hs[2] = {hist[0], hist[1]};
        Tmp a, b, c;
        if constexpr (!ALL) a = b = c = Tmp{};
        if constexpr (ENC) {
            if (on0) a.v = rp[0].r0[i + 2];
            if (on1) b.v = rp[1].r0[i + 1];
            if (on2) c.v = rp[2].r0[i];
        }
        if (on0) phase1<0>(a, i + 2);
        if (on1) phase1<1>(b, i + 1);
        if (on2) phase1<2>(c, i);
        if (on0) phase2<0>(a, hs);
        if (on1) phase2<1>(b, hs);
        if (on2) phase2<2>(c, hs);
        if (on0) phase3<0>(a);
        if (on1) phase3<1>(b);
        if (on2) phase3<2>(c);
        if (on0) phase4<0>(a);
        if (on1) phase4<1>(b);
        if (on2) phase4<2>(c);
        if (on0) phase5<0>(a);
        if (on1) phase5<1>(b);
        if (on2) phase5<2>(c);
        if (on0) phase6<0>(a);
        if (on1) phase6<1>(b);
        if (on2) phase6<2>(c);
        if (on0) phase7<0>(a);
        if (on1) phase7<1>(b);
        if (on2) phase7<2>(c);
        if constexpr (!ALL) if (!on0) hist[0] >>= 16; // keep channel 0 aligned with i after its row has ended
    }
    void row(int W) {
        int i = -2;
        for (; i < 0; ++i) step<false>(i, W);
        for (; i + 2 < W; ++i) step<true>(i, W);
        for (; i < W; ++i) step<false>(i, W);
    }
};

int rows_per_block(int W) { return std::max(1, BLOCK_SAMPLES / (3 * W)); }

template <Kind K>
std::vector<uint8_t> enc_rows(const uint8_t* rgb, int W, int y0, int y1, const Mode& md) {
    RansEnc E;
    Stripe<true, K> S(W, y1 - y0);
    S.E = &E;
    const int H = y1 - y0, rb = rows_per_block(W);
    E.ops.reserve(size_t(std::min(rb, H)) * W * 9);
    for (int y = 0; y < H; ++y) {
        const uint8_t* q = rgb + size_t(y0 + y) * W * 3;
        S.begin_row(y);
        for (int x = 0; x < W; ++x, q += 3) {
            int16_t c[3];
            fwd_rct(md.rct, q[0], q[1], q[2], c);
            for (int k = 0; k < 3; ++k) S.rp[k].r0[x] = c[k];
        }
        S.row(W);
        S.end_row(y);
        if ((y + 1) % rb == 0 || y + 1 == H) E.flush();
    }
    return std::move(E.out);
}

template <Kind K>
bool dec_rows(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, const Mode& md) {
    RansDec D(buf, len);
    Stripe<false, K> S(W, y1 - y0);
    S.D = &D;
    const int H = y1 - y0, rb = rows_per_block(W);
    for (int y = 0; y < H; ++y) {
        D.reserve(size_t(W) * 18 + 64); // up to three 16-bit words per sample
        if (y % rb == 0) D.start();
        uint8_t* q = rgb + size_t(y0 + y) * W * 3;
        S.begin_row(y);
        S.row(W);
        const int16_t *a = S.rp[0].r0, *b = S.rp[1].r0, *d = S.rp[2].r0;
        int bad = 0;
        for (int x = 0; x < W; ++x, q += 3) {
            int r, g, l;
            inv_rct(md.rct, a[x], b[x], d[x], r, g, l);
            bad |= r | g | l;
            q[0] = uint8_t(r); q[1] = uint8_t(g); q[2] = uint8_t(l);
        }
        if ((bad & ~255) || D.overrun()) return false;
        S.end_row(y);
        if (((y + 1) % rb == 0 || y + 1 == H) && !D.ends_clean()) return false;
    }
    return D.all_read();
}

} // namespace

std::vector<uint8_t> enc_stripe(const uint8_t* rgb, int W, int y0, int y1, const Mode& m) {
    switch (m.kind) {
        case Kind::Fast: return enc_rows<Kind::Fast>(rgb, W, y0, y1, m);
        case Kind::Match: return enc_rows<Kind::Match>(rgb, W, y0, y1, m);
        default: return enc_rows<Kind::Full>(rgb, W, y0, y1, m);
    }
}

bool dec_stripe(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, const Mode& m) {
    switch (m.kind) {
        case Kind::Fast: return dec_rows<Kind::Fast>(buf, len, rgb, W, y0, y1, m);
        case Kind::Match: return dec_rows<Kind::Match>(buf, len, rgb, W, y0, y1, m);
        default: return dec_rows<Kind::Full>(buf, len, rgb, W, y0, y1, m);
    }
}

} // namespace codec_ll::photo
