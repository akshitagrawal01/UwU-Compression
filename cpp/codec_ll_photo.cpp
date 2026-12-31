// Photo model of the lossless codec.
//
// Rows are coded in groups of 16. All 16 rows advance together, each three pixels behind the row above
// it, so every sample still sees its neighbours above and to the left, and the arithmetic of 16 samples
// runs in one vector.
// Prediction: four experts (a blend of fixed predictors, one adaptive filter per row, one shared
// adaptive filter, and a least-squares filter fitted to the 16 rows above) are blended by their
// recent errors. The size of the residual is one of 16 tokens, coded with the average of two or three
// adaptive tables; sign and low bits follow. Entropy coder: 32 interleaved 32-bit rANS states over one
// word stream.
// All arithmetic is integer or plain IEEE single precision in a fixed order, so the AVX2 and the
// plain C++ build give the same bytes.
#include "codec_ll_photo.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

#include "codec_ll_colour.hpp"
#include "codec_simd16.hpp"

#define INLINE inline __attribute__((always_inline))
#define INLINE_L __attribute__((always_inline))
// The large loops. Only AVX2 keeps everything in registers when they are one function; without it they stay apart,
// which browsers also compile much sooner.
#if defined(__AVX2__)
#define BIG_L INLINE_L
#define BIG INLINE
#else
#define BIG_L __attribute__((noinline))
#define BIG BIG_L
#endif

namespace codec_ll::photo {
namespace {
using namespace simd16;

constexpr int L = 16;         // rows (lanes) per group
constexpr int SKEW = 3;       // each row is this many pixels behind the row above
constexpr int ABOVE = 3;      // rows of the group above that are read
constexpr int MARGIN = 32;    // padding pixels on both sides of a stored row
constexpr int RING = 16;      // steps kept of samples and residuals
constexpr int ERING = 8;      // steps kept of prediction errors
constexpr int LANES = 32;     // values stored per step: ABOVE + L, rounded up
constexpr int NFIX = 4;       // fixed predictors
constexpr int NEXP = 4;       // experts
constexpr int MAXTAPS = 24;
constexpr int TILE = 64;      // steps that share one least-squares fit
constexpr int FIT_STEP = 4;   // every 4th step is used for the fit
constexpr int NTOK = 16;      // residual size tokens
constexpr int LV = 32;        // energy levels
constexpr int PBITS = 15;     // probability resolution
constexpr int PTOT = 1 << PBITS;
constexpr int SBITS = 10;     // resolution of the sign probability
constexpr uint32_t RANS_LOW = 1u << 16;
constexpr int BLOCK_SAMPLES = 1 << 18; // the rANS states restart after about this many samples

constexpr int TOK_BASE[NTOK + 1] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 11, 15, 19, 27, 43, 75, 139, 1163};
constexpr int TOK_BITS[NTOK] = {0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 6, 5}; // the last token has 5 more bits
constexpr int CTX_ENERGY = 0;            // error energy, size of the earlier channels' residuals
constexpr int CTX_GRAD = LV * 8;         // gradients
constexpr int CTX_SEEN = CTX_GRAD + 365; // remembered value: 8 levels of trust, its token
constexpr int NCTX = CTX_SEEN + 8 * 16;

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
    uint8_t tok[1024];     // residual size -> token
    uint16_t rate[256];    // adaptation speed of the token tables
    uint16_t srate[256];   // adaptation speed of the sign tables
    uint16_t weight[8][2]; // share of tables 0 and 1, share of table 2, by trust in the remembered value
    alignas(32) uint16_t mask[NTOK][16]; // 0xFFFF where lane > token
    uint8_t place[256][8]; // refill: which of the next words goes to which state

    Tables() {
        for (int m = 0, t = 0; m < 1024; ++m) {
            while (t < 15 && m >= TOK_BASE[t + 1]) ++t;
            tok[m] = uint8_t(t);
        }
        for (int n = 0; n < 256; ++n) {
            rate[n] = uint16_t(std::max(65536.0 / 100.0, std::min(65535.0, 65536.0 / (n + 1.6))));
            srate[n] = uint16_t(std::max(65536.0 / 128.0, 65536.0 / (n + 4.0)));
        }
        constexpr int SHARE[8] = {0, 1, 1, 2, 2, 3, 3, 3}; // quarters
        for (int i = 0; i < 8; ++i) {
            weight[i][0] = uint16_t(16250 * (4 - SHARE[i]) / 4);
            weight[i][1] = uint16_t(32500 * SHARE[i] / 4);
        }
        for (int t = 0; t < NTOK; ++t)
            for (int k = 0; k < 16; ++k) mask[t][k] = k > t ? 0xFFFF : 0;
        for (int m = 0; m < 256; ++m)
            for (int k = 0, n = 0; k < 8; ++k) place[m][k] = uint8_t(m >> k & 1 ? n++ : 0);
    }
};
const Tables& tab() {
    static const Tables t;
    return t;
}
alignas(32) constexpr uint16_t RAMP[16] = {0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60};

// ---------------------------------------------------------------- entropy coder
// States 0..15 hold the tokens of the 16 lanes, 16..31 their signs and low bits.
struct RansDec {
    alignas(32) uint32_t x[2 * L]{};
    const uint8_t* p;
    const uint8_t* end;     // end of the readable bytes
    std::vector<uint8_t> tail;
    size_t zeros = 0;       // padding bytes that follow the real data in `tail`

    RansDec(const uint8_t* d, size_t n) : p(d), end(d + n) {}
    // Makes sure `need` bytes can be read: near the end, continue in a zero-padded copy.
    void reserve(size_t need) {
        if (size_t(end - p) >= need || !tail.empty()) return;
        const size_t left = size_t(end - p);
        tail.assign(left + 2 * need, 0);
        if (left) std::memcpy(tail.data(), p, left);
        p = tail.data();
        end = tail.data() + tail.size();
        zeros = 2 * need;
    }
    bool overrun() const { return p > end - zeros; }
    bool all_read() const { return p == end - zeros; }
    void start() {
        for (uint32_t& s : x) {
            s = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
            p += 4;
        }
    }
    bool ends_clean() const {
        for (const uint32_t s : x)
            if (s != RANS_LOW) return false;
        return true;
    }
    INLINE void refill(uint32_t& s) {
        if (s < RANS_LOW) {
            s = s << 16 | uint32_t(p[0]) | uint32_t(p[1]) << 8;
            p += 2;
        }
    }
#if defined(__AVX2__)
    INLINE __m256i refill(__m256i s, const Tables& T) {
        const __m256i low = _mm256_cmpeq_epi32(_mm256_srli_epi32(s, 16), _mm256_setzero_si256());
        const uint32_t m = uint32_t(_mm256_movemask_ps(_mm256_castsi256_ps(low)));
        const __m256i w = _mm256_permutevar8x32_epi32(
            _mm256_cvtepu16_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p))),
            _mm256_cvtepu8_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(T.place[m]))));
        p += 2 * __builtin_popcount(m);
        return _mm256_blendv_epi8(s, _mm256_or_si256(_mm256_slli_epi32(s, 16), w), low);
    }
#endif
};

struct RansEnc {
    struct Op { uint16_t start, freq; uint8_t bits, st, nraw, raw; };
    std::vector<Op> ops;
    std::vector<uint8_t> out;
    std::vector<uint16_t> words;

    // One symbol of `bits` probability bits, then nraw plain bits (bits + nraw <= 16).
    INLINE void put(int st, uint32_t start, uint32_t freq, int bits, int nraw = 0, uint32_t raw = 0) {
        ops.push_back({uint16_t(start), uint16_t(freq), uint8_t(bits), uint8_t(st), uint8_t(nraw), uint8_t(raw)});
    }
    void flush() {
        words.clear();
        uint32_t x[2 * L];
        for (uint32_t& s : x) s = RANS_LOW;
        for (size_t i = ops.size(); i-- > 0;) {
            const Op& o = ops[i];
            uint32_t& s = x[o.st];
            const uint32_t f = o.freq;
            if (uint64_t(s) >= (uint64_t(f) << (32 - o.bits - o.nraw))) { words.push_back(uint16_t(s)); s >>= 16; }
            s = ((((s / f) << o.bits) + s % f + o.start) << o.nraw) | o.raw;
        }
        for (const uint32_t s : x)
            for (int k = 0; k < 4; ++k) out.push_back(uint8_t(s >> (8 * k)));
        const size_t at = out.size();
        out.resize(at + 2 * words.size());
        uint8_t* o = out.data() + at;
        for (size_t i = words.size(); i-- > 0; o += 2) { o[0] = uint8_t(words[i]); o[1] = uint8_t(words[i] >> 8); }
        ops.clear();
    }
};

// ---------------------------------------------------------------- model state
struct SignCtx { uint16_t p; uint8_t n; uint8_t pad; };
constexpr int SEEN_BITS = 14; // entry: value << 16 | check bits | trust (3 bits)

struct alignas(64) Channel {
    alignas(32) uint16_t cdf[NCTX][16];          // P(token < lane) * 65536, lane 0 is always 0
    uint8_t cnt[NCTX];
    SignCtx sg[3][LV * 32];
    uint32_t seen[1 << SEEN_BITS];
    alignas(32) int16_t w1[MAXTAPS / 2][2][16];  // filter 1: one set of weights per lane, taps in pairs
    alignas(16) int32_t w2[MAXTAPS];             // filter 2: one set for all lanes, 8 more bits
    alignas(16) int16_t w2_top[MAXTAPS];         // w2 without these bits
    // The last steps: lane k of the group is at index ABOVE + k, the rows of the group above come before.
    // Row k at step s holds pixel s - SKEW * k.
    alignas(64) int16_t v[RING][LANES], r[RING][LANES];       // samples, residual sizes
    alignas(64) uint16_t efix[ERING][NFIX][LANES], eexp[ERING][NEXP][LANES]; // errors of predictors and experts
    alignas(32) int16_t fit[TILE / FIT_STEP][MAXTAPS + 1][16];  // taps and target of the steps used for the fit
};

struct Rows { // one channel
    std::vector<int16_t> above[ABOVE], above_r[ABOVE]; // the last rows of the group above
    std::vector<uint16_t> above_fix, above_exp;        // errors of the last row
    std::vector<int16_t> px;                           // the current group: [step][lane]
    std::vector<int32_t> cov;                          // per tile: sums of products of the taps
    std::vector<int16_t> w3;                           // per tile: fitted weights
};

constexpr int NCOV = (MAXTAPS + 1) * (MAXTAPS + 2) / 2;
constexpr int taps(int ch) { return 16 + 4 * ch; }

// Sums of products over the stored steps: a[i * (i + 1) / 2 + j], j <= i. Exact integers.
void accumulate(const int16_t (*x)[MAXTAPS + 1][16], int steps, int n, int32_t* a) {
    for (int i = 0; i <= n; ++i)
        for (int j = 0; j <= i; j += 4) {
            D s0 = dset(0), s1 = s0, s2 = s0, s3 = s0;
            const int k = std::min(i - j + 1, 4); // products beyond the diagonal are not stored
            for (int t = 0; t < steps; ++t) {
                const V xi = load(x[t][i]);
                s0 = dadd(s0, madd(xi, load(x[t][j])));
                if (k > 1) s1 = dadd(s1, madd(xi, load(x[t][j + 1])));
                if (k > 2) s2 = dadd(s2, madd(xi, load(x[t][j + 2])));
                if (k > 3) s3 = dadd(s3, madd(xi, load(x[t][j + 3])));
            }
            *a++ = dsum(s0);
            if (k > 1) *a++ = dsum(s1);
            if (k > 2) *a++ = dsum(s2);
            if (k > 3) *a++ = dsum(s3);
        }
}

// Least squares: weights (Q13) that predict the target from n taps. l, m, r: sums of this tile and its neighbours.
void solve(const int32_t* l, const int32_t* m, const int32_t* r, int n, int16_t* w) {
    alignas(32) float A[MAXTAPS][32];
    for (int i = 0, k = 0; i <= n; ++i)
        for (int j = 0; j <= i; ++j, ++k)
            if (j < n) A[j][i] = float(2 * m[k] + l[k] + r[k]);
    float inv[MAXTAPS], x[MAXTAPS];
    for (int k = 0; k < n; ++k) A[k][k] += 32.0f;
    for (int k = 0; k < n; ++k) {
        inv[k] = 1.0f / std::max(A[k][k], 8.0f);
        for (int i = k + 1; i < n; ++i) {
            const float f = A[k][i] * inv[k];
            for (int j = i; j <= n; ++j) A[i][j] -= f * A[k][j];
        }
    }
    for (int k = n - 1; k >= 0; --k) {
        float s = A[k][n];
        for (int j = k + 1; j < n; ++j) s -= A[k][j] * x[j];
        x[k] = std::max(-3.9f, std::min(3.9f, s * inv[k]));
        w[k] = int16_t(std::lrintf(x[k] * 8192.0f));
    }
}

// ---------------------------------------------------------------- one stripe
template <bool ENC, bool SEEN>
struct Stripe {
    const Tables& T = tab();
    const int W, steps, tiles;
    std::unique_ptr<Channel[]> C{new Channel[3]};
    Rows R[3];
    RansDec* rd = nullptr;
    RansEnc* re = nullptr;

    // What a channel still has to learn from its last step. This is done while the tokens of the next
    // channel are coded, because each of the two leaves the processor waiting for the other half of the time.
    struct Pending {
        bool any = false;
        alignas(32) uint16_t energy[L], grad[L];
        alignas(32) int16_t neg[L], pred[L];
        alignas(32) int32_t tok[L];
        uint16_t seen_ctx[L], key[L];
        uint8_t trust[L];
        uint32_t* seen[L];
        SignCtx* sign[L];
        const int16_t* val;
    } pend[3];

    explicit Stripe(int w) : W(w), steps(w + SKEW * (L - 1)), tiles((steps + TILE - 1) / TILE) {
        const size_t n = size_t(W) + 2 * MARGIN;
        for (int c = 0; c < 3; ++c) {
            Channel& q = C[c];
            std::memset(static_cast<void*>(&q), 0, sizeof(q));
            for (int i = 0; i < NCTX; ++i)
                for (int k = 0; k < 16; ++k) q.cdf[i][k] = uint16_t(k * 4096);
            for (int l = 0; l < LV; ++l)
                for (int j = 0; j < 8; ++j) {
                    std::memcpy(q.cdf[CTX_ENERGY + l * 8 + j], PRIOR[l], 32);
                    q.cnt[CTX_ENERGY + l * 8 + j] = 2;
                }
            for (auto& g : q.sg)
                for (SignCtx& s : g) s = {32768, 0, 0};
            // all filters start as 0.35 N + 0.35 NE (Q13), relative to W
            for (auto& half : q.w1[3])
                for (int16_t& x : half) x = 2867;
            q.w2[6] = q.w2[7] = 2867 << 8;
            q.w2_top[6] = q.w2_top[7] = 2867;
            Rows& r = R[c];
            for (int k = 0; k < ABOVE; ++k) { r.above[k].assign(n, 0); r.above_r[k].assign(n, 0); }
            r.above_fix.assign(n * NFIX, 0);
            r.above_exp.assign(n * NEXP, 0);
            r.px.assign(size_t(steps) * L, 0);
            r.cov.assign(size_t(tiles + 2) * NCOV, 0); // an empty tile at both ends
            r.w3.assign(size_t(tiles) * MAXTAPS, 0);
            for (int t = 0; t < tiles; ++t) r.w3[size_t(t) * MAXTAPS + 6] = r.w3[size_t(t) * MAXTAPS + 7] = 2867;
        }
    }
    int16_t* sample(int c, int row) { return R[c].px.data() + SKEW * row * L + row; } // pixel x is at [x * L]

    // Codes the next `rows` (up to 16) rows.
    void group(int rows) {
        for (int c = 0; c < 3; ++c)
            for (int s = -RING; s < 0; ++s) {
                Channel& q = C[c];
                rows_above(c, s);
                store(q.v[s & (RING - 1)] + ABOVE, set(R[c].above[ABOVE - 1][MARGIN]));
                store(q.r[s & (RING - 1)] + ABOVE, set(0));
                for (auto& e : q.efix[s & (ERING - 1)]) store(e + ABOVE, set(0));
                for (auto& e : q.eexp[s & (ERING - 1)]) store(e + ABOVE, set(0));
            }
        int s = 0;
        const int full = rows == L ? W : 0; // steps SKEW * (L - 1) .. full - 1 have all lanes inside the picture
        const auto edge = [&](int to) {
            for (; s < to; ++s) { step<0, false>(s, rows); step<1, false>(s, rows); step<2, false>(s, rows); }
        };
        edge(std::min(SKEW * (L - 1), steps));
        for (; s < full; ++s) { step<0, true>(s, rows); step<1, true>(s, rows); step<2, true>(s, rows); }
        learn_all<2>();
        edge(steps);
        for (int c = 0; c < 3; ++c) end_group(c);
    }

private:
    void rows_above(int c, int s) {
        Channel& q = C[c];
        const Rows& r = R[c];
        const int last = W + 2 * MARGIN - 1;
        for (int j = 0; j < ABOVE; ++j) {
            const size_t a = size_t(std::min(MARGIN + s + SKEW * (ABOVE - j), last));
            q.v[s & (RING - 1)][j] = r.above[j][a];
            q.r[s & (RING - 1)][j] = r.above_r[j][a];
        }
        const size_t a = size_t(std::min(MARGIN + s + SKEW, last));
        for (int j = 0; j < NFIX; ++j) q.efix[s & (ERING - 1)][j][ABOVE - 1] = r.above_fix[a * NFIX + size_t(j)];
        for (int j = 0; j < NEXP; ++j) q.eexp[s & (ERING - 1)][j][ABOVE - 1] = r.above_exp[a * NEXP + size_t(j)];
    }

    void end_group(int c) {
        Rows& r = R[c];
        for (int j = 0; j < ABOVE; ++j) {
            int16_t *a = r.above[j].data() + MARGIN, *b = r.above_r[j].data() + MARGIN;
            for (int x = 1; x <= MARGIN; ++x) { a[-x] = a[0]; b[-x] = 0; }
            for (int x = W; x < W + MARGIN; ++x) { a[x] = a[W - 1]; b[x] = b[W - 1]; }
        }
        const auto pad = [&](std::vector<uint16_t>& e, ptrdiff_t n) {
            uint16_t *first = e.data() + MARGIN * n, *last = first + (W - 1) * n;
            for (ptrdiff_t x = 1; x <= MARGIN; ++x)
                for (ptrdiff_t j = 0; j < n; ++j) { first[j - x * n] = first[j]; last[j + x * n] = last[j]; }
        };
        pad(r.above_fix, NFIX);
        pad(r.above_exp, NEXP);
        for (int t = 0; t < tiles; ++t) {
            const int32_t* m = r.cov.data() + size_t(t + 1) * NCOV;
            solve(m - NCOV, m, m + NCOV, taps(c), r.w3.data() + size_t(t) * MAXTAPS);
        }
    }

    INLINE void adapt(Channel& q, int i, V mask) {
        const int n = q.cnt[i];
        const V c = load(q.cdf[i]);
        store(q.cdf[i], add(sub(c, vxor(mulhi_u(vxor(c, mask), set(T.rate[n])), mask)), mask));
        q.cnt[i] = uint8_t(n + (n < 255));
    }
    template <int CH>
    BIG void learn(int k) {
        Channel& q = C[CH];
        const Pending& b = pend[CH];
        const int t = b.tok[k];
        const V mask = load(T.mask[t]);
        adapt(q, b.energy[k], mask);
        adapt(q, b.grad[k], mask);
        SignCtx& g = *b.sign[k];
        g.p = uint16_t(int(g.p) + (((int(uint16_t(b.neg[k])) - int(g.p)) * (int(T.srate[g.n]) & -int(t != 0))) >> 16));
        g.n = uint8_t(g.n + int((g.n < 255) & (t != 0)));
        if constexpr (SEEN && CH > 0) {
            adapt(q, b.seen_ctx[k], mask);
            const uint32_t val = uint16_t(b.val[k]), old = *b.seen[k] >> 16;
            const int trust = b.trust[k];
            *b.seen[k] = uint32_t(b.key[k]) | uint32_t(1 + (old == val ? std::min(6, trust) : 0)) | (trust < 3 ? val : old) << 16;
        }
    }
    template <int CH>
    void learn_all() {
        for (int k = 0; pend[CH].any && k < L; ++k) learn<CH>(k);
        pend[CH].any = false;
    }

    // Codes one sample in each lane. ALL: every lane is inside the picture.
    template <int CH, bool ALL>
    BIG void step(int s, int rows) {
        Channel& q = C[CH];
        rows_above(CH, s);
        // Row `up` above, column x + dx
        const auto at = [&](const Channel& f, int up, int dx) INLINE_L { return load(f.v[(s - SKEW * up + dx) & (RING - 1)] + ABOVE - up); };
        const auto res = [&](int up, int dx) INLINE_L { return load(q.r[(s - SKEW * up + dx) & (RING - 1)] + ABOVE - up); };
        const int e0 = (s - SKEW) & (ERING - 1), e1 = (e0 - 1) & (ERING - 1), e2 = (e0 + 1) & (ERING - 1), e3 = (s - 1) & (ERING - 1);
        // 2 N + NW + NE + 2 W of the errors
        const auto near = [&](const auto& e, int j) INLINE_L {
            return add(add(shl<1>(add(load(e[e0][j] + ABOVE - 1), load(e[e3][j] + ABOVE))), load(e[e1][j] + ABOVE - 1)), load(e[e2][j] + ABOVE - 1));
        };

        // Fixed predictors * 8, weighted by about 1 / error^2.
        const V w = at(q, 0, -1), ww = at(q, 0, -2), n = at(q, 1, 0), nw = at(q, 1, -1), ne = at(q, 1, 1), nn = at(q, 2, 0);
        const V w8 = shl<3>(w), n8 = shl<3>(n), ne8 = shl<3>(ne);
        const V fix[NFIX] = {sub(add(n8, w8), shl<3>(nw)), sub(add(w8, ne8), n8), sub(add(n8, shl<2>(n)), shl<2>(nn)), sub(add(w8, shl<2>(w)), shl<2>(ww))};
        F2 num = fset(0), den = num;
        for (int j = 0; j < NFIX; ++j) {
            const F2 g = inv2(from_u16(near(q.efix, j)) + fset(1));
            num = num + g * from_i16(fix[j]);
            den = den + g;
        }
        const V lo = vmin(vmin(n8, w8), ne8), hi = vmax(vmax(n8, w8), ne8);
        V ex[NEXP];
        ex[0] = vmax(lo, vmin(hi, packs(round(num / den))));

        // Adaptive filters on differences to W; earlier channels: differences to their W.
        constexpr int N = taps(CH);
        V d[MAXTAPS];
        const V tap[16] = {at(q, 0, -4), at(q, 0, -3), ww, at(q, 1, 2), at(q, 1, -2), nw, n, ne,
                           at(q, 2, -2), at(q, 2, -1), nn, at(q, 2, 1), at(q, 3, -1), at(q, 3, 0), at(q, 3, 1), at(q, 3, 2)};
        for (int j = 0; j < 16; ++j) d[j] = sub(tap[j], w);
        const auto cross = [&](int o, const Channel& f) INLINE_L {
            const V b = at(f, 0, -1);
            d[o] = sub(at(f, 1, -1), b); d[o + 1] = sub(at(f, 1, 0), b); d[o + 2] = sub(at(f, 1, 1), b); d[o + 3] = sub(at(f, 0, 0), b);
        };
        if constexpr (CH > 0) cross(16, C[CH - 1]);
        if constexpr (CH > 1) cross(20, C[0]);
        V dl[N / 2], dh[N / 2];
        const D zero = dset(0);
        D2 len{zero, zero}, s1 = len, s2 = len, s3 = len;
        const int16_t* w3 = R[CH].w3.data() + size_t(s / TILE) * MAXTAPS;
        for (int j = 0; j < N / 2; ++j) {
            dl[j] = zip_lo(d[2 * j], d[2 * j + 1]);
            dh[j] = zip_hi(d[2 * j], d[2 * j + 1]);
            len = dadd(len, D2{madd(dl[j], dl[j]), madd(dh[j], dh[j])});
            s1 = dadd(s1, D2{madd(dl[j], load(q.w1[j][0])), madd(dh[j], load(q.w1[j][1]))});
            const D g2 = pair(q.w2_top + 2 * j);
            s2 = dadd(s2, D2{madd16(dl[j], g2), madd16(dh[j], g2)});
            const D g3 = pair(w3 + 2 * j);
            s3 = dadd(s3, D2{madd16(dl[j], g3), madd16(dh[j], g3)});
        }
        const auto filtered = [&](D2 x) INLINE_L {
            const D r = dset(512);
            return vmax(set(-4096), vmin(set(4088), adds(w8, packs(dsar<10>(dadd(x, D2{r, r}))))));
        };
        ex[1] = filtered(s1);
        ex[2] = filtered(s2);
        ex[3] = filtered(s3);

        // Blend of the experts by about 1 / error^4.
        const V l0 = near(q.eexp, 0), l1 = near(q.eexp, 1);
        num = den = fset(0);
        for (int j = 0; j < NEXP; ++j) {
            const F2 g = inv4(from_u16(j == 0 ? l0 : j == 1 ? l1 : near(q.eexp, j)) + fset(60));
            num = num + g * from_i16(ex[j]);
            den = den + g;
        }
        V p8 = packs(round(num / den));
        if constexpr (CH == 0) p8 = vmax(sub(lo, set(128)), vmin(add(hi, set(128)), p8));
        p8 = add(p8, set(4));
        const V pred = sar<3>(p8), frac = vand(p8, set(7));

        // Contexts.
        const V en = add(add(shl<2>(add(res(1, 0), res(0, -1))), shl<1>(add(res(1, -1), res(1, 1)))), add(res(2, 0), res(0, -2)));
        const V energy = add(add(en, shr<1>(en)), sub(shr<1>(l1), shr<4>(l1)));
        const D2 eb = bits(from_u16(energy) + fset(21)); // 4 levels per octave of energy + 21
        const D off21 = dset(-0x41A80000);
        const V level = vmin(set(LV - 1), packs(dsar<21>(dadd(eb, D2{off21, off21}))));
        V cr = set(0);
        if constexpr (CH > 0) {
            V c = load(C[0].r[s & (RING - 1)] + ABOVE);
            if constexpr (CH == 2) c = shr<1>(add(add(c, set(1)), shl<1>(load(C[1].r[s & (RING - 1)] + ABOVE))));
            for (const int t : {0, 1, 2, 4, 7, 12, 24}) cr = sub(cr, gt(c, set(t)));
        }
        const auto quant = [&](V x) INLINE_L { // gradient -> -4..4
            const V a = vabs(x);
            V m = set(0);
            for (const int t : {0, 2, 6, 20}) m = sub(m, gt(a, set(t)));
            return sign(m, x);
        };
        const V grad = add(add(mul(quant(sub(ne, n)), set(81)), mul(quant(sub(n, nw)), set(9))), quant(sub(nw, w)));
        const V flip = vand(gt(set(0), grad), set(1));

        if constexpr (SEEN) learn_all<CH>(); // only true after an edge step
        Pending& b = pend[CH];
        alignas(32) uint16_t sctx[L];
        store(b.energy, add(shl<3>(level), cr));
        store(b.grad, add(vabs(grad), set(CTX_GRAD)));
        store(b.pred, pred);
        store(sctx, add(shl<5>(level), add(shl<2>(frac), shl<1>(flip))));

        // Tokens of all lanes, then signs and low bits.
        int16_t *vals = q.v[s & (RING - 1)] + ABOVE, *sizes = q.r[s & (RING - 1)] + ABOVE;
        int16_t* px = R[CH].px.data() + size_t(s) * L;
        b.val = vals;
        alignas(32) int16_t val[L], size[L];
        alignas(32) int32_t range[L], pneg[L]{}; // range: start | end << 16
        const auto out = [&](int k) INLINE_L { const int x = s - SKEW * k; return !ALL && (x < 0 || x >= W || k >= rows); };
        constexpr bool MEM = SEEN && CH > 0;
        uint8_t mem_tok[L], mem_side[L];
        if constexpr (MEM) remember<CH, ALL>(s, rows, pred, mem_tok, mem_side);
        constexpr int BEFORE = (CH + 2) % 3;
        [[maybe_unused]] const bool teach = ALL && pend[BEFORE].any;
        const auto tokens = [&]() BIG_L {
            for (int k = 0; k < L; ++k) {
                if (out(k)) { b.tok[k] = 0; range[k] = 0; continue; }
                V m;
                if constexpr (MEM) {
                    const uint16_t* g = T.weight[b.trust[k]];
                    const V g0 = set(g[0]);
                    m = add(add(mulhi_u(load(q.cdf[b.energy[k]]), g0), mulhi_u(load(q.cdf[b.grad[k]]), g0)), mulhi_u(load(q.cdf[b.seen_ctx[k]]), set(g[1])));
                } else {
                    m = add(mulhi_u(load(q.cdf[b.energy[k]]), set(16250)), mulhi_u(load(q.cdf[b.grad[k]]), set(16250)));
                }
                m = add(m, load(RAMP));
                alignas(32) uint16_t cum[18];
                store(cum, m);
                cum[16] = uint16_t(PTOT);
                int t;
                if constexpr (ENC) {
                    t = T.tok[std::abs(px[k] - b.pred[k])];
                    re->put(k, cum[t], uint32_t(cum[t + 1] - cum[t]), PBITS);
                } else {
                    const int slot = int(rd->x[k] & uint32_t(PTOT - 1));
                    t = 15 - count(gt(m, set(slot)));
                }
                b.tok[k] = t;
                std::memcpy(&range[k], cum + t, 4); // cum[t] | cum[t + 1] << 16
                if constexpr (ALL) if (teach) learn<BEFORE>(k);
            }
        };
        tokens();
        if constexpr (ALL) pend[BEFORE].any = false;
        for (int k = 0; k < L; ++k) {
            if (out(k)) continue;
            const int t = b.tok[k];
            int side = 0;
            if constexpr (MEM) side = mem_tok[k] == t ? mem_side[k] : 0;
            b.sign[k] = &q.sg[side][sctx[k] + int(t == 1)];
            pneg[k] = b.sign[k]->p >> (16 - SBITS);
        }
        for (int32_t& p : pneg) p = std::max(20, std::min(1004, p));
        if constexpr (ENC) {
            for (int k = 0; k < L; ++k) {
                if (out(k)) continue;
                const int e = px[k] - b.pred[k], m = std::abs(e), t = b.tok[k], bitsn = TOK_BITS[t], p = pneg[k];
                val[k] = px[k];
                size[k] = int16_t(m);
                if (t) re->put(L + k, uint32_t(e < 0 ? 0 : p), uint32_t(e < 0 ? p : (1 << SBITS) - p), SBITS, bitsn, uint32_t(m - TOK_BASE[t]) & ((1u << bitsn) - 1));
            }
            for (int k = 0; k < L; ++k)
                if (!out(k) && b.tok[k] == 15) re->put(L + k, uint32_t(size[k] - TOK_BASE[15]) >> 5, 1, 5);
        } else {
            decode<ALL>(s, rows, b.tok, range, pneg, b.pred, val, size);
            for (int k = 0; !ALL && k < L; ++k)
                if (!out(k)) px[k] = val[k];
            if constexpr (ALL) store(px, load(val));
        }
        if constexpr (!ALL) {
            const int p = (s - 1) & (RING - 1);
            for (int k = 0; k < L; ++k)
                if (out(k)) {
                    const bool left = s < SKEW * k; // left of the picture: the sample above; right of it: repeat the last one
                    val[k] = q.v[p][ABOVE + k - int(left)];
                    size[k] = left ? int16_t(0) : q.r[p][ABOVE + k];
                }
        }
        const V v = load(val);
        store(vals, v);
        store(sizes, load(size));
        store(b.neg, gt(pred, v));
        if constexpr (ALL) b.any = true;
        else for (int k = 0; k < L; ++k) if (!out(k)) learn<CH>(k);

        // The last rows are read by the next group. This group is already past these columns.
        for (int j = 0; j < ABOVE; ++j) {
            const int k = L - ABOVE + j, x = s - SKEW * k;
            if (!ALL && (x < 0 || x >= W)) continue;
            R[CH].above[j][size_t(MARGIN + x)] = val[k];
            R[CH].above_r[j][size_t(MARGIN + x)] = size[k];
        }

        // Update the predictors.
        const V v8 = shl<3>(v);
        const int e = s & (ERING - 1);
        for (int j = 0; j < NFIX; ++j) store(q.efix[e][j] + ABOVE, vabs(sub(v8, fix[j])));
        for (int j = 0; j < NEXP; ++j) store(q.eexp[e][j] + ABOVE, vabs(sub(v8, ex[j])));
        if (const int x = s - SKEW * (L - 1); x >= 0) {
            uint16_t *f = R[CH].above_fix.data() + size_t(MARGIN + x) * NFIX, *g = R[CH].above_exp.data() + size_t(MARGIN + x) * NEXP;
            for (int j = 0; j < NFIX; ++j) f[j] = q.efix[e][j][ABOVE + L - 1];
            for (int j = 0; j < NEXP; ++j) g[j] = q.eexp[e][j][ABOVE + L - 1];
        }
        V on = set(-1);
        if constexpr (!ALL) {
            alignas(32) int16_t m[L];
            for (int k = 0; k < L; ++k) m[k] = out(k) ? 0 : -1;
            on = load(m);
        }
        const D sixteen = dset(16);
        const F2 inv = fset(1) / from_i32(dadd(len, D2{sixteen, sixteen}));
        const auto gain = [&](V x, float mu) INLINE_L { return vand(on, packs(round(clamp(from_i16(sub(v8, x)) * (fset(mu) * inv), 32000.0f)))); };
        const V g1 = gain(ex[1], 200000.0f), g2 = gain(ex[2], 600000.0f), g1l = zip_lo(g1, g1), g1h = zip_hi(g1, g1);
        for (int j = 0; j < N / 2; ++j) {
            store(q.w1[j][0], adds(load(q.w1[j][0]), mulhrs(shl<5>(dl[j]), g1l)));
            store(q.w1[j][1], adds(load(q.w1[j][1]), mulhrs(shl<5>(dh[j]), g1h)));
        }
        for (int j = 0; j < N; j += 4) nudge4(q.w2 + j, q.w2_top + j, madd(d[j], g2), madd(d[j + 1], g2), madd(d[j + 2], g2), madd(d[j + 3], g2));
        if (s % FIT_STEP == 0) {
            auto& f = q.fit[s % TILE / FIT_STEP];
            for (int j = 0; j < N; ++j) store(f[j], ALL ? d[j] : vand(on, d[j]));
            store(f[N], vand(on, sub(v, w)));
        }
        if (s % TILE == TILE - 1 || s == steps - 1)
            accumulate(q.fit, s % TILE / FIT_STEP + 1, N, R[CH].cov.data() + size_t(s / TILE + 1) * NCOV);
    }

    // Looks up the last value that came with the same earlier channels.
    template <int CH, bool ALL>
    BIG void remember(int s, int rows, V pred, uint8_t* tok, uint8_t* side) {
        Channel& q = C[CH];
        Pending& b = pend[CH];
        alignas(32) uint16_t x[L], y[L];
        store(x, load(C[0].v[s & (RING - 1)] + ABOVE));
        store(y, CH == 1 ? shr<2>(add(pred, set(512))) : add(load(C[1].v[s & (RING - 1)] + ABOVE), set(256)));
        alignas(32) uint32_t h[L];
        for (int k = 0; k < L; ++k) h[k] = (uint32_t(x[k]) * 512u + y[k]) * 2654435761u;
        for (int k = 0; k < L; ++k) {
            const int px = s - SKEW * k;
            if (!ALL && (px < 0 || px >= W || k >= rows)) continue;
            uint32_t* e = &q.seen[h[k] >> (32 - SEEN_BITS)];
            const uint32_t key = (h[k] >> 3) & 0xFFF8, old = *e;
            const int trust = int(old & 7 & (0u - uint32_t((old & 0xFFF8) == key)));
            const int dist = (int(int16_t(old >> 16)) - b.pred[k]) & -int(trust != 0);
            b.seen[k] = e;
            b.key[k] = uint16_t(key);
            b.trust[k] = uint8_t(trust);
            tok[k] = T.tok[std::abs(dist)];
            side[k] = uint8_t((2 - int(dist < 0)) & -int(trust != 0));
            b.seen_ctx[k] = uint16_t(CTX_SEEN + trust * 16 + tok[k]);
        }
    }

    // Takes the found tokens off the states, then reads signs and low bits.
    template <bool ALL>
    BIG void decode(int s, int rows, const int32_t* tok, const int32_t* range, const int32_t* pneg, const int16_t* pred, int16_t* val, int16_t* size) {
        constexpr int ONE = 1 << SBITS;
        RansDec& R0 = *rd;
#if defined(__AVX2__)
        if constexpr (ALL) {
            const auto ld = [](const void* p) INLINE_L { return _mm256_load_si256(static_cast<const __m256i*>(p)); };
            for (int h = 0; h < 2 * 8; h += 8) {
                const __m256i x = ld(R0.x + h), r = ld(range + h), st = _mm256_and_si256(r, _mm256_set1_epi32(0xFFFF)), f = _mm256_sub_epi32(_mm256_srli_epi32(r, 16), st);
                const __m256i y = _mm256_add_epi32(_mm256_mullo_epi32(f, _mm256_srli_epi32(x, PBITS)), _mm256_sub_epi32(_mm256_and_si256(x, _mm256_set1_epi32(PTOT - 1)), st));
                _mm256_store_si256(reinterpret_cast<__m256i*>(R0.x + h), R0.refill(y, T));
            }
            alignas(16) static constexpr uint8_t EXTRA[16] = {0, 0, 0, 0, 0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 6, 5};
            alignas(16) static constexpr uint8_t BASE[16] = {0, 1, 2, 3, 4, 5, 6, 7, 9, 11, 15, 19, 27, 43, 75, 139};
            const auto pick = [](const uint8_t* t, __m256i i) INLINE_L {
                return _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i*>(t))), _mm256_or_si256(i, _mm256_set1_epi32(int(0x80808000))));
            };
            __m256i mag[2], neg[2];
            int big = 0;
            for (int h = 0; h < 2; ++h) {
                const __m256i t = ld(tok + 8 * h), none = _mm256_cmpeq_epi32(t, _mm256_setzero_si256()), eb = pick(EXTRA, t);
                __m256i y = ld(R0.x + L + 8 * h);
                mag[h] = _mm256_add_epi32(pick(BASE, t), _mm256_andnot_si256(_mm256_sllv_epi32(_mm256_set1_epi32(-1), eb), y));
                y = _mm256_srlv_epi32(y, eb);
                // a zero residual has no sign: p = 0 leaves the state as it is
                const __m256i p = _mm256_andnot_si256(none, ld(pneg + 8 * h)), slot = _mm256_and_si256(y, _mm256_set1_epi32(ONE - 1));
                neg[h] = _mm256_cmpgt_epi32(p, slot);
                const __m256i f = _mm256_blendv_epi8(_mm256_sub_epi32(_mm256_set1_epi32(ONE), p), p, neg[h]);
                y = _mm256_add_epi32(_mm256_mullo_epi32(f, _mm256_srli_epi32(y, SBITS)), _mm256_sub_epi32(slot, _mm256_andnot_si256(neg[h], p)));
                _mm256_store_si256(reinterpret_cast<__m256i*>(R0.x + L + 8 * h), R0.refill(y, T));
                big |= _mm256_movemask_epi8(_mm256_cmpeq_epi32(t, _mm256_set1_epi32(15)));
            }
            V m = _mm256_permute4x64_epi64(_mm256_packs_epi32(mag[0], mag[1]), 0xD8);
            const V ng = _mm256_permute4x64_epi64(_mm256_packs_epi32(neg[0], neg[1]), 0xD8);
            if (__builtin_expect(big != 0, 0)) {
                store(size, m);
                for (int k = 0; k < L; ++k)
                    if (tok[k] == 15) size[k] = int16_t(size[k] + more(k));
                m = load(size);
            }
            store(size, m);
            store(val, vmax(set(-256), vmin(set(255), add(load(pred), sub(vxor(m, ng), ng))))); // damaged data must stay in range
            return;
        }
#endif
        const auto out = [&](int k) { const int x = s - SKEW * k; return !ALL && (x < 0 || x >= W || k >= rows); };
        for (int k = 0; k < L; ++k) {
            if (out(k)) continue;
            uint32_t& x = R0.x[k];
            const uint32_t st = uint32_t(range[k]) & 0xFFFF, f = (uint32_t(range[k]) >> 16) - st;
            x = f * (x >> PBITS) + (x & uint32_t(PTOT - 1)) - st;
            R0.refill(x);
        }
        bool neg[L]{};
        for (int k = 0; k < L; ++k) {
            if (out(k)) continue;
            const int t = tok[k], eb = TOK_BITS[t];
            uint32_t& y = R0.x[L + k];
            size[k] = int16_t(TOK_BASE[t] + int(y & ((1u << eb) - 1)));
            if (!t) continue;
            y >>= eb;
            const uint32_t slot = y & uint32_t(ONE - 1), p = uint32_t(pneg[k]);
            neg[k] = slot < p;
            y = neg[k] ? p * (y >> SBITS) + slot : (uint32_t(ONE) - p) * (y >> SBITS) + slot - p;
            R0.refill(y);
        }
        for (int k = 0; k < L; ++k) {
            if (out(k)) continue;
            if (tok[k] == 15) size[k] = int16_t(size[k] + more(k));
            val[k] = int16_t(std::max(-256, std::min(255, pred[k] + (neg[k] ? -size[k] : size[k]))));
        }
    }
    int more(int k) { // the upper bits of a large residual
        uint32_t& y = rd->x[L + k];
        const int a = int(y & 31) << 5;
        y >>= 5;
        rd->refill(y);
        return a;
    }
};

int groups_per_block(int W) { return std::max(1, BLOCK_SAMPLES / (3 * W * L)); }

void put_varint(std::vector<uint8_t>& o, uint32_t v) {
    for (; v > 127; v >>= 7) o.push_back(uint8_t(v | 128));
    o.push_back(uint8_t(v));
}
bool get_varint(const uint8_t*& p, const uint8_t* end, uint32_t& v) {
    v = 0;
    for (int s = 0; s < 32; s += 7) {
        if (p == end) return false;
        v |= uint32_t(*p & 127) << s;
        if (!(*p++ & 128)) return true;
    }
    return false;
}

struct Except { uint32_t gap; uint8_t rgb[3]; }; // gap: pixels since the one before

template <bool SEEN>
std::vector<uint8_t> enc_rows(const uint8_t* rgb, int W, int y0, int y1, int rct) {
    RansEnc E;
    Stripe<true, SEEN> S(W);
    S.re = &E;
    const int H = y1 - y0, gb = groups_per_block(W);
    E.ops.reserve(size_t(std::min(gb * L, H)) * size_t(W) * 6);
    std::vector<Except> list;
    std::vector<int16_t> up(rct == RCT_JPEG ? size_t(W) * 3 : 0);
    uint32_t last = 0;
    for (int y = 0; y < H; y += L) {
        const int rows = std::min(L, H - y);
        for (int k = 0; k < rows; ++k) {
            const uint8_t* q = rgb + size_t(y0 + y + k) * size_t(W) * 3;
            int16_t* o[3] = {S.sample(0, k), S.sample(1, k), S.sample(2, k)};
            int16_t c[3], left[3] = {128, 0, 0};
            for (int x = 0; x < W; ++x, q += 3) {
                if (rct == RCT_JPEG) {
                    int16_t* a = up.data() + size_t(x) * 3;
                    const int16_t p[3] = {left[0], int16_t((left[1] + a[1]) >> 1), int16_t((left[2] + a[2]) >> 1)};
                    if (!rgb_to_jpeg(q[0], q[1], q[2], p, c)) {
                        const uint32_t pos = uint32_t(y + k) * uint32_t(W) + uint32_t(x);
                        list.push_back({pos - last, {q[0], q[1], q[2]}});
                        last = pos;
                    }
                    std::copy(c, c + 3, left);
                    std::copy(c, c + 3, a);
                } else {
                    fwd_rct(rct, q[0], q[1], q[2], c);
                }
                for (int j = 0; j < 3; ++j) o[j][size_t(x) * L] = c[j];
            }
        }
        S.group(rows);
        if ((y / L + 1) % gb == 0 || y + L >= H) E.flush();
    }
    if (rct != RCT_JPEG) return std::move(E.out);
    std::vector<uint8_t> out;
    put_varint(out, uint32_t(list.size()));
    for (const Except& e : list) {
        put_varint(out, e.gap);
        out.insert(out.end(), e.rgb, e.rgb + 3);
    }
    out.insert(out.end(), E.out.begin(), E.out.end());
    return out;
}

template <bool SEEN>
bool dec_rows(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, int rct) {
    const int H = y1 - y0, gb = groups_per_block(W);
    const uint8_t *p = buf, *const end = buf + len;
    const uint8_t* list = nullptr;
    uint32_t count = 0;
    if (rct == RCT_JPEG) { // check the list, use it at the end
        if (!get_varint(p, end, count)) return false;
        list = p;
        uint64_t pos = 0;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t gap;
            if (!get_varint(p, end, gap) || end - p < 3) return false;
            p += 3;
            pos += gap;
            if (pos >= uint64_t(H) * uint64_t(W)) return false;
        }
    }
    RansDec D(p, size_t(end - p));
    Stripe<false, SEEN> S(W);
    S.rd = &D;
    for (int y = 0; y < H; y += L) {
        const int rows = std::min(L, H - y);
        D.reserve(size_t(W + SKEW * L) * 3 * 3 * L * 2 + 256); // up to three 16-bit words per sample
        if (y / L % gb == 0) D.start();
        S.group(rows);
        if (D.overrun()) return false;
        if (((y / L + 1) % gb == 0 || y + L >= H) && !D.ends_clean()) return false;
        int bad = 0;
        for (int k = 0; k < rows; ++k) {
            uint8_t* q = rgb + size_t(y0 + y + k) * size_t(W) * 3;
            const int16_t *a = S.sample(0, k), *b = S.sample(1, k), *d = S.sample(2, k);
            if (rct == RCT_JPEG) {
                for (int x = 0; x < W; ++x, q += 3) {
                    int r, g, l;
                    jpeg_to_rgb(a[size_t(x) * L], b[size_t(x) * L], d[size_t(x) * L], r, g, l);
                    q[0] = uint8_t(r); q[1] = uint8_t(g); q[2] = uint8_t(l);
                }
            } else {
                for (int x = 0; x < W; ++x, q += 3) {
                    int r, g, l;
                    inv_rct(rct, a[size_t(x) * L], b[size_t(x) * L], d[size_t(x) * L], r, g, l);
                    bad |= r | g | l;
                    q[0] = uint8_t(r); q[1] = uint8_t(g); q[2] = uint8_t(l);
                }
            }
        }
        if (bad & ~255) return false;
    }
    if (!D.all_read()) return false;
    uint8_t* q = rgb + size_t(y0) * size_t(W) * 3;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t gap = 0;
        get_varint(list, end, gap);
        q += size_t(gap) * 3;
        std::copy(list, list + 3, q);
        list += 3;
    }
    return true;
}

} // namespace

std::vector<uint8_t> enc_stripe(const uint8_t* rgb, int W, int y0, int y1, const Mode& m) {
    return m.memory ? enc_rows<true>(rgb, W, y0, y1, m.rct) : enc_rows<false>(rgb, W, y0, y1, m.rct);
}

bool dec_stripe(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, const Mode& m) {
    return m.memory ? dec_rows<true>(buf, len, rgb, W, y0, y1, m.rct) : dec_rows<false>(buf, len, rgb, W, y0, y1, m.rct);
}

} // namespace codec_ll::photo
