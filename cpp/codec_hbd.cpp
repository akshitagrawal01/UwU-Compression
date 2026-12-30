#include "codec_hbd.hpp"
#include "codec_thread.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <exception>
#include <memory>
#include <stdexcept>

namespace codec_hbd {
namespace {

constexpr uint8_t MAGIC[4] = {'U', 'H', 'B', '1'};
constexpr size_t HEADER = 20;
constexpr int MAX_STRIPES = 256;

inline void put_u32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
inline uint32_t get_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// ---------------------------------------------------------------------------------------------------
// Binary range coder with 16-bit probabilities of a 1 bit.

struct Enc {
    static constexpr bool ENC = true;
    std::vector<uint8_t> out;
    uint32_t lo = 0, hi = 0xFFFFFFFFu;
    int code(int bit, uint32_t p1) { // p1 in 1..65535
        const uint32_t mid = lo + uint32_t((uint64_t(hi - lo) * p1) >> 16);
        if (bit) hi = mid; else lo = mid + 1;
        shift();
        return bit;
    }
    void shift() {
        while (((lo ^ hi) & 0xFF000000u) == 0) {
            out.push_back(uint8_t(hi >> 24));
            lo <<= 8;
            hi = (hi << 8) | 255;
        }
    }
    uint32_t raw(uint32_t v, int n) { // n <= 8 equally likely bits
        if (hi - lo < 0x10000u) { for (int i = n - 1; i >= 0; --i) code(int((v >> i) & 1), 32768); return v; }
        const uint32_t r = (hi - lo) >> n;
        lo += r * v;
        hi = lo + r - 1;
        shift();
        return v;
    }
    void finish() { for (int i = 0; i < 4; ++i) { out.push_back(uint8_t(lo >> 24)); lo <<= 8; } }
};

struct Dec {
    static constexpr bool ENC = false;
    const uint8_t* p;
    const uint8_t* end;
    uint32_t lo = 0, hi = 0xFFFFFFFFu, x = 0;
    int past_end = 0;
    Dec(const uint8_t* b, size_t n) : p(b), end(b + n) { for (int i = 0; i < 4; ++i) x = (x << 8) | next(); }
    uint32_t next() {
        if (p < end) return *p++;
        if (++past_end > 16) throw std::runtime_error("UHB1 stream is truncated");
        return 0;
    }
    int code(int, uint32_t p1) {
        const uint32_t mid = lo + uint32_t((uint64_t(hi - lo) * p1) >> 16);
        const int bit = x <= mid;
        if (bit) hi = mid; else lo = mid + 1;
        shift();
        return bit;
    }
    void shift() {
        while (((lo ^ hi) & 0xFF000000u) == 0) {
            lo <<= 8;
            hi = (hi << 8) | 255;
            x = (x << 8) | next();
        }
    }
    uint32_t raw(uint32_t, int n) {
        if (hi - lo < 0x10000u) { uint32_t r = 0; while (n--) r = (r << 1) | uint32_t(code(0, 32768)); return r; }
        const uint32_t r = (hi - lo) >> n;
        const uint32_t v = std::min((x - lo) / r, (1u << n) - 1);
        lo += r * v;
        hi = lo + r - 1;
        shift();
        return v;
    }
};

// ---------------------------------------------------------------------------------------------------
// Logistic mixing in integers. stretch(p) = ln(p / (1 - p)) * 256, squash is its inverse.

struct Tables {
    int16_t stretch[4096];
    uint16_t squash[4096]; // index (x + 2048), x in -2048..2047, 16-bit output
    uint16_t rate[128];    // 65536 / (n + 1.6)
    Tables() {
        // 1/(1+e^-x) by a fixed-point table so that every platform gets the same integers
        static const int k[33] = {1,2,3,6,10,16,27,45,73,120,194,310,488,747,1101,1546,2047,2549,2994,
                                  3348,3607,3785,3901,3975,4022,4050,4068,4079,4085,4089,4092,4093,4094};
        auto sq12 = [&](int d) { // 12-bit in/out
            if (d > 2047) return 4095;
            if (d < -2047) return 0;
            const int w = d & 127, i = (d >> 7) + 16;
            return (k[i] * (128 - w) + k[i + 1] * w + 64) >> 7;
        };
        int pi = 0;
        for (int x = -2047; x <= 2047; ++x) {
            const int v = sq12(x);
            for (int j = pi; j <= v; ++j) stretch[j] = int16_t(x);
            pi = v + 1;
        }
        for (int j = pi; j < 4096; ++j) stretch[j] = 2047;
        for (int x = -2048; x < 2048; ++x) {
            const int c = std::max(-2047, x);
            const int w = c & 127, i = (c >> 7) + 16;
            const int v = (k[i] * (128 - w) + k[std::min(32, i + 1)] * w) >> 3; // 16-bit
            squash[x + 2048] = uint16_t(std::clamp(v, 24, 65535 - 24));
        }
        for (int n = 0; n < 128; ++n) rate[n] = uint16_t(655360 / (n * 10 + 16));
    }
};
const Tables& tables() { static const Tables t; return t; }

// Adaptive probability: 16-bit value plus a hit counter that slows adaptation down to 1/limit.
struct Prob {
    uint16_t p = 32768, n = 0;
    void update(int bit, int limit, const Tables& T) {
        p = uint16_t(std::clamp(int(p) + ((((bit << 16) - bit - int(p)) * int(T.rate[n])) >> 16), 32, 65503));
        if (n < limit) ++n;
    }
};

constexpr int NIN = 3;

struct Mixer {
    const Tables& T;
    int st[NIN];
    Prob* pr[NIN];
    int k = 0;
    explicit Mixer(const Tables& t) : T(t) {}
    void add(Prob& p) { st[k] = T.stretch[p.p >> 4]; pr[k++] = &p; }

    template <typename C>
    int code(C& rc, int bit, int32_t* w, int limit) {
        int64_t dot = 0;
        for (int i = 0; i < k; ++i) dot += int64_t(w[i]) * st[i];
        const int d = int(std::clamp<int64_t>(dot >> 16, -2047, 2047));
        const int p = T.squash[d + 2048];
        bit = rc.code(bit, uint32_t(p));
        const int err = ((bit << 16) - p) >> 4;
        for (int i = 0; i < k; ++i) {
            w[i] = std::clamp(w[i] + ((st[i] * err + 0x1000) >> 13), -(1 << 24), 1 << 24);
            Prob& q = *pr[i];
            q.p = uint16_t(std::clamp(int(q.p) + ((((bit << 16) - bit - int(q.p)) * int(T.rate[q.n])) >> 16), 16, 65519));
            if (q.n < limit) ++q.n;
        }
        k = 0;
        return bit;
    }
};

template <typename C>
int code_simple(C& rc, int bit, Prob& q, int limit, const Tables& T) {
    bit = rc.code(bit, q.p);
    q.update(bit, limit, T);
    return bit;
}

// ---------------------------------------------------------------------------------------------------
// Least-squares predictor. Statistics are kept per block of BW columns, so the training window is a
// real 2-D neighbourhood (blocks to the left, above and above-right). Only + - * / on doubles are
// used: with -ffp-contract=off every platform gets the same weights.

constexpr int NV = 24;  // row stride of the matrices (variables + target, multiple of 4)
constexpr int BW = 16;

struct Ols {
    int n = 0, nb = 0;
    std::vector<double> S;            // nb * NV * NV, lower triangle, row n is the target
    double C[NV * NV];                // statistics of the current block in this row
    double w[NV];
    double prior[NV];
    double* at(int b) { return S.data() + size_t(b) * NV * NV; }
    void init(int vars, int width) {
        n = vars;
        nb = (width + BW - 1) / BW;
        S.assign(size_t(nb) * NV * NV, 0.0);
        std::fill(C, C + NV * NV, 0.0);
        std::fill(w, w + NV, 0.0);
        std::fill(prior, prior + NV, 0.0);
    }
    void add(const double* __restrict v, double weight) { // v[n] is the target
        for (int i = 0; i <= n; ++i) {
            const double a = v[i] * weight;
            double* __restrict r = C + i * NV;
            const int e = (i + 4) & ~3;
            for (int j = 0; j < e; ++j) r[j] += a * v[j];
        }
    }
    void end_block(int b, double keep) {
        double* s = at(b);
        for (int i = 0; i <= n; ++i) {
            const int e = (i + 4) & ~3;
            for (int j = 0; j < e; ++j) s[i * NV + j] = s[i * NV + j] * keep + C[i * NV + j];
        }
        std::fill(C, C + NV * NV, 0.0);
    }
    void solve(int b);
};

void Ols::solve(int b) {
    double A[NV * NV];
    const double* s0 = at(b);
    const double* s1 = at(b > 0 ? b - 1 : b);
    const double* s2 = at(b + 1 < nb ? b + 1 : b);
    double tr = 0.0;
    for (int i = 0; i <= n; ++i) {
        const int e = (i + 4) & ~3;
        for (int j = 0; j < e; ++j) A[i * NV + j] = s0[i * NV + j] + s1[i * NV + j] + s2[i * NV + j];
        if (i < n) tr += A[i * NV + i];
    }
    const double reg = tr / n * 0.0001 + 0.02;
    double* t = A + n * NV;
    for (int i = 0; i < n; ++i) {
        A[i * NV + i] += reg;
        t[i] += reg * prior[i];
    }
    // LDL^T, right-looking on columns stored as rows of U = D * L^T
    double U[NV * NV];
    for (int i = 0; i < n; ++i) for (int j = i; j < n; ++j) U[i * NV + j] = A[j * NV + i];
    for (int i = 0; i < n; ++i) U[i * NV + n] = t[i];
    for (int k = 0; k < n; ++k) {
        const double d = U[k * NV + k];
        if (!(d > 1e-12)) return; // keep the previous weights
        const double inv = 1.0 / d;
        const double* rk = U + k * NV;
        for (int i = k + 1; i < n; ++i) {
            const double f = rk[i] * inv;
            double* ri = U + i * NV;
            for (int j = i; j <= n; ++j) ri[j] -= f * rk[j];
        }
    }
    double x[NV];
    for (int i = n - 1; i >= 0; --i) {
        double v = U[i * NV + n];
        for (int j = i + 1; j < n; ++j) v -= U[i * NV + j] * x[j];
        x[i] = v / U[i * NV + i];
        if (!(x[i] > -16.0 && x[i] < 16.0)) return;
    }
    for (int i = 0; i < n; ++i) w[i] = x[i];
}

// ---------------------------------------------------------------------------------------------------

constexpr int PAD = 4;
constexpr int NLEV = 80;  // energy levels, 4 per octave
constexpr int NP = 4;     // predictors in the blend

inline int bitlen(uint32_t v) { return v ? 32 - __builtin_clz(v) : 0; }

// round(4 * log2(v)) style level for v >= 0
inline int level4(uint32_t v) {
    if (v < 4) return int(v);
    const int n = bitlen(v) - 1;
    return std::min(NLEV - 1, 4 * (n - 1) + int((v >> (n - 2)) & 3));
}

struct Channel {
    std::vector<int32_t> buf, ebuf;
    std::vector<float> pbuf;
    int32_t *r0, *r1, *r2;       // samples: current row, the one above, two above
    int32_t *e0, *e1, *e2;       // signed residuals
    float *q0, *q1;              // absolute error of each predictor, NP per pixel
    Ols ols;
    Prob nb1[NLEV][24], nb2[4 * 8 * 8][24], nb3[24 * 4][24], nbf[5 * 5 * 4 * 3 * 5][24];
    Prob man[2][24][4], low[24][4], sgn[3][300];
    int32_t wn[24][NIN], wm[8][NIN], ws[2][NIN];
    Prob rep[16];
    int32_t bias_s[1024];
    int32_t bias_n[1024];

    void init(int W, int mid) {
        const int s = W + 2 * PAD;
        buf.assign(size_t(s) * 3, mid);
        ebuf.assign(size_t(s) * 3, 0);
        pbuf.assign(size_t(s) * 2 * NP, 0.f);
        r0 = buf.data() + PAD; r1 = r0 + s; r2 = r1 + s;
        e0 = ebuf.data() + PAD; e1 = e0 + s; e2 = e1 + s;
        q0 = pbuf.data() + PAD * NP; q1 = q0 + size_t(s) * NP;
        for (auto& a : wn) for (auto& v : a) v = 22000;
        for (auto& a : wm) for (auto& v : a) v = 32000;
        for (auto& a : ws) for (auto& v : a) v = 24000;
        std::fill(std::begin(bias_s), std::end(bias_s), 0);
        std::fill(std::begin(bias_n), std::end(bias_n), 0);
    }
    void next_row() {
        std::swap(r2, r1); std::swap(r1, r0);
        std::swap(e2, e1); std::swap(e1, e0);
        std::swap(q0, q1);
    }
    void begin_row() { // left border: the first sample of the row above
        for (int i = 1; i <= PAD; ++i) { r0[-i] = r1[0]; e0[-i] = e1[0]; }
        for (int i = 0; i < PAD * NP; ++i) q0[i - PAD * NP] = q1[i % NP];
    }
    void end_row(int W) {
        for (int i = 0; i < PAD; ++i) { r0[W + i] = r0[W - 1]; e0[W + i] = e0[W - 1]; }
        for (int i = 0; i < PAD * NP; ++i) q0[W * NP + i] = q0[(W - 1) * NP + i % NP];
    }
};

template <typename C>
int32_t code_residual(C& rc, Channel& ch, Mixer& mx, int32_t e, int lev, int olev, int tex, int dis,
                      int sctx1, int sctx2, int sctx3, int fine) {
    // n = bit length of |e|, coded as steps away from the expected value kx
    const int kx = std::clamp((lev - 9) / 4, 0, 17);
    const uint32_t m = uint32_t(e < 0 ? -e : e);
    int n = C::ENC ? bitlen(m) : 0;
    const int f = lev & 3;
    const int rel = std::clamp(olev - lev + 12, 0, 23);
    const int rdis = std::clamp(dis - lev + 14, 0, 23) / 3;
    const int rtex = std::clamp(tex - lev + 14, 0, 23) / 3;
    Prob* c1 = ch.nb1[lev];
    Prob* c2 = fine >= 0 ? ch.nbf[fine] : ch.nb2[(f * 8 + rdis) * 8 + rtex];
    Prob* c3 = ch.nb3[rel * 4 + f];
    auto step = [&](int slot, int bit) {
        mx.add(c1[slot]); mx.add(c2[slot]); mx.add(c3[slot]);
        return mx.code(rc, bit, ch.wn[slot], 126);
    };
    int cur = kx;
    if (step(0, n > kx)) {
        for (cur = kx + 1; cur < 18; ++cur) if (!step(std::min(cur - kx, 11), n > cur)) break;
    } else {
        for (; cur > 0; --cur) if (!step(12 + std::min(kx - cur, 11), n < cur)) break;
    }
    n = cur;
    if (n == 0) return 0;
    uint32_t v = 1;
    if (n >= 2) { // top bit below the leading one: modelled; the next: adaptive; the rest are noise
        const int nr = std::clamp(n - kx + 4, 0, 7);
        int i = n - 2;
        mx.add(ch.man[0][n][f]);
        mx.add(ch.man[1][nr * 3 + std::min(2, rdis / 3)][f]);
        v = 2 | uint32_t(mx.code(rc, int((m >> i) & 1), ch.wm[nr], 126));
        if (i > 0) { --i; v = (v << 1) | uint32_t(code_simple(rc, int((m >> i) & 1), ch.low[n][v & 1], 126, mx.T)); }
        while (i > 0) {
            const int k = std::min(i, 8);
            i -= k;
            v = (v << k) | rc.raw((m >> i) & ((1u << k) - 1), k);
        }
    }
    if (v > 131071) throw std::runtime_error("UHB1 residual out of range");
    mx.add(ch.sgn[0][sctx1]); mx.add(ch.sgn[1][sctx2]); mx.add(ch.sgn[2][sctx3]);
    const int neg = mx.code(rc, e < 0, ch.ws[n > 1], 126);
    return neg ? -int32_t(v) : int32_t(v);
}

inline int sgn3(int v) { return v > 0 ? 2 : v < 0 ? 0 : 1; }

inline int med3(int a, int b, int c) { return std::max(std::min(a, b), std::min(std::max(a, b), c)); }

// Encodes (px is read) or decodes (px is written) rows [y0, y1).
template <typename C, typename Sample>
void code_stripe(C& rc, Sample* px, int W, int y0, int y1, int nc, const int* maxv, bool fast) {
    const Tables& T = tables();
    Mixer mx(T);
    std::vector<std::unique_ptr<Channel>> ch(static_cast<size_t>(nc));
    // order: green, red, blue, alpha; each channel may look at up to two finished ones
    static const int ORD[5][4] = {{0}, {0}, {0, 1}, {1, 0, 2}, {1, 0, 2, 3}};
    const int* ord = ORD[nc];
    for (int k = 0; k < nc; ++k) {
        ch[size_t(k)] = std::make_unique<Channel>();
        Channel& c = *ch[size_t(k)];
        c.init(W, (maxv[ord[k]] + 1) / 2);
        const int refs = (nc >= 3 && k < 3) ? k : 0;
        if (!fast) {
            c.ols.init(10 + (refs >= 1 ? 7 : 0) + (refs >= 2 ? 4 : 0), W);
            double* p = c.ols.prior;
            p[0] = p[2] = 0.75; p[1] = -0.5;
            if (refs >= 1) { p[10] = 1.0; p[11] = p[12] = -0.75; p[14] = 0.5; }
            std::copy(p, p + NV, c.ols.w);
        }
    }
    for (int y = y0; y < y1; ++y) {
        Sample* row = px + size_t(y) * size_t(W) * size_t(nc);
        for (int k = 0; k < nc; ++k) {
            Channel& c = *ch[size_t(k)];
            const int pc = ord[k];
            const int refs = (nc >= 3 && k < 3) ? k : 0;
            const Channel* g = refs >= 1 ? ch[size_t(k - 1)].get() : nullptr;
            const Channel* h = refs >= 2 ? ch[size_t(k - 2)].get() : nullptr;
            const int mxv = maxv[pc];
            c.begin_row();
            if (mxv == 0) { // constant channel: nothing is coded
                std::fill(c.r0, c.r0 + W, 0);
                if constexpr (!C::ENC) for (int x = 0; x < W; ++x) row[size_t(x) * nc + pc] = 0;
                c.end_row(W);
                continue;
            }
            int32_t *r0 = c.r0, *r1 = c.r1, *r2 = c.r2, *e0 = c.e0, *e1 = c.e1, *e2 = c.e2;
            const int nv = c.ols.n;
            for (int x = 0; x < W; ++x) {
                const int w = r0[x - 1], n = r1[x], nw = r1[x - 1], ne = r1[x + 1];
                const int ww = r0[x - 2], nn = r2[x], nne = r2[x + 1];
                // context energy, 16x the typical |residual|
                const uint32_t en = uint32_t(4 * std::abs(e0[x - 1]) + 4 * std::abs(e1[x]) + 2 * std::abs(e1[x - 1])
                                  + 2 * std::abs(e1[x + 1]) + 2 * std::abs(e0[x - 2]) + 2 * std::abs(e2[x]));
                double v[NV];
                float pr[NP];
                int cg = 0;
                if (g) cg = g->r0[x] - med3(g->r0[x - 1], g->r1[x], g->r0[x - 1] + g->r1[x] - g->r1[x - 1]);
                const double base = (w + n) * 0.5;
                if (!fast) {
                    if ((x & (BW - 1)) == 0) c.ols.solve(x / BW);
                    v[0] = w - base; v[1] = nw - base; v[2] = n - base; v[3] = ne - base; v[4] = ww - base;
                    v[5] = nn - base; v[6] = nne - base; v[7] = r1[x - 2] - base; v[8] = r1[x + 2] - base;
                    v[9] = r2[x - 1] - base;
                    if (g) {
                        const double gb = (g->r0[x - 1] + g->r1[x]) * 0.5;
                        v[10] = g->r0[x] - gb; v[11] = g->r0[x - 1] - gb; v[12] = g->r1[x] - gb;
                        v[13] = g->r0[x + 1] - gb; v[14] = g->r1[x - 1] - gb; v[15] = g->r1[x + 1] - gb;
                        v[16] = g->r2[x] - gb;
                    }
                    if (h) {
                        const double hb = (h->r0[x - 1] + h->r1[x]) * 0.5;
                        v[17] = h->r0[x] - hb; v[18] = h->r0[x - 1] - hb; v[19] = h->r1[x] - hb;
                        v[20] = h->r1[x - 1] - hb;
                    }
                    double s = base;
                    for (int i = 0; i < nv; ++i) s += c.ols.w[i] * v[i];
                    pr[0] = float(std::min(std::max(s, 0.0), double(mxv)));
                } else {
                    pr[0] = float(w + (ne - n) * 0.5f + cg);
                }
                pr[1] = float(med3(w, n, w + n - nw) + cg);
                pr[2] = float(g ? med3(w, n, w + n - nw) + cg / 2 : (w + ne) * 0.5f);
                pr[3] = float((w + n) * 0.5f + (ne - nw) * 0.25f + (g ? g->r0[x] - ((g->r0[x - 1] + g->r1[x]) * 0.5f + (g->r1[x + 1] - g->r1[x - 1]) * 0.25f) : 0.f));
                float *q0 = c.q0 + size_t(x) * NP, *q1 = c.q1 + size_t(x) * NP;
                float sw = 0.f, sp = 0.f, lo = pr[0], hi = pr[0];
                for (int i = 0; i < NP; ++i) {
                    float q = q0[i - NP] * 2 + q1[i] * 2 + q1[i - NP] + q1[i + NP] + q0[i - 2 * NP] + 1.0f;
                    q = 1.0f / (q * q);
                    sw += q; sp += q * (pr[i]);
                    lo = std::min(lo, pr[i]); hi = std::max(hi, pr[i]);
                }
                float pf = sp / sw;
                const int lev = level4(en);
                const int bctx = (((n > pf) + 2 * (w > pf) + 4 * (ne > pf) + 8 * (nw > pf) + 16 * (2 * n - nn > pf) + 32 * (2 * w - ww > pf)) * 16 + std::min(15, lev / 4)) & 1023;
                pf += float(c.bias_s[bctx]) / float(16 * (c.bias_n[bctx] + 4));
                pf = std::min(std::max(pf, 0.f), float(mxv));
                const int pi = int(pf * 4.0f + 0.5f);
                const int pred = std::min(mxv, (pi + 1) >> 2);
                const int frac = pi & 3;
                const int dis = level4(uint32_t(std::min(hi - lo, 1e6f) * 4.0f));
                const int tex = level4(uint32_t(std::abs(w - nw) + std::abs(n - nw) + std::abs(n - ne)) * 2);
                const int eg = g ? g->e0[x] : e0[x - 1], eh = h ? h->e0[x] : e1[x + 1];
                const int olev = g ? level4(uint32_t(6 * std::abs(eg) + 2 * std::abs(g->e0[x - 1]) + 2 * std::abs(g->e0[x + 1])
                                  + (h ? 6 * std::abs(eh) : 3 * std::abs(g->e1[x]) + 3 * std::abs(eg))))
                                   : level4(uint32_t(16 * std::max(std::abs(e0[x - 1]), std::abs(e1[x]))));
                // small residuals: look at the exact difference to the plain gradient
                const int gd = std::clamp(w + n - nw + (g ? g->r0[x] - g->r0[x - 1] - g->r1[x] + g->r1[x - 1] : 0) - pred, -2, 2) + 2;
                const int gd2 = std::clamp(w + n - nw - pred, -2, 2) + 2;
                const int fine = lev < 20 ? (((gd * 5 + gd2) * 4 + frac) * 3 + sgn3(eg)) * 5 + lev / 4 : -1;
                int32_t e = 0;
                if constexpr (C::ENC) e = int32_t(row[size_t(x) * nc + pc]) - pred;
                // Flat areas, or a constant difference to the finished channel: is it the same again?
                // Asked only where that is likely enough; the statistics are kept either way.
                bool same = false;
                Prob* rep = nullptr;
                int cand = 0;
                const int dw = g ? w - g->r0[x - 1] : w, dn = g ? n - g->r1[x] : n;
                if (dw == dn) {
                    cand = dw + (g ? g->r0[x] : 0);
                    const int dnw = g ? nw - g->r1[x - 1] : nw, dne = g ? ne - g->r1[x + 1] : ne;
                    rep = &c.rep[((dnw == dw) + 2 * (dne == dw)) * 4 + std::min(3, lev / 6)];
                    if (rep->p >= 32768 && cand >= 0 && cand <= mxv) {
                        same = rc.code(pred + e == cand, rep->p) != 0;
                        if (same) e = cand - pred;
                    }
                }
                if (!same) e = code_residual(rc, c, mx, e, lev, olev, tex, dis,
                                  (sgn3(eg) * 9 + sgn3(e0[x - 1]) * 3 + sgn3(e1[x])) * 4 + frac,
                                  fine >= 0 ? fine / 5 : 0,
                                  std::min(26, dis / 3) * 4 + (pr[0] > pf ? 2 : 0) + (pr[1] > pf ? 1 : 0), fine);
                const int val = pred + e;
                if (rep) rep->update(val == cand, 126, T);
                if constexpr (!C::ENC) {
                    if (val < 0 || val > mxv) throw std::runtime_error("UHB1 sample out of range");
                    row[size_t(x) * nc + pc] = Sample(val);
                }
                r0[x] = val;
                e0[x] = e;
                for (int i = 0; i < NP; ++i) q0[i] = std::abs(float(val) - pr[i]);
                {
                    int32_t& bs = c.bias_s[bctx];
                    int32_t& bn = c.bias_n[bctx];
                    bs += int32_t((float(val) - pf) * 16.0f);
                    if (++bn >= 256) { bn >>= 1; bs /= 2; }
                }
                if (!fast) {
                    v[nv] = val - base;
                    const double d = double(en) + 8.0;
                    c.ols.add(v, 16.0 / d);
                    if ((x & (BW - 1)) == BW - 1 || x == W - 1) c.ols.end_block(x / BW, 0.8);
                }
            }
            c.end_row(W);
        }
        for (auto& c : ch) c->next_row();
    }
}

// ---------------------------------------------------------------------------------------------------
// Value map: PNG files often hold 10, 12 or 14-bit samples stretched to 16 bits, or a tone curve that
// leaves gaps. When a channel uses at most 3/4 of its range, the used values are numbered 0, 1, 2, ...

template <typename C>
void code_map(C& rc, std::vector<uint8_t>& used) {
    const Tables& T = tables();
    auto p1 = std::make_unique<Prob[]>(256 * 3);
    size_t gap = 0, last_gap = 0; // zeros since the last used value, and the gap before it
    for (size_t v = 0; v < used.size(); ++v) {
        const int rel = gap < last_gap ? 0 : gap == last_gap ? 1 : 2;
        const int bit = code_simple(rc, used[v], p1[size_t(rel) * 256 + std::min<size_t>(gap, 255)], 60, T);
        used[v] = uint8_t(bit);
        if (bit) { last_gap = gap; gap = 0; } else ++gap;
    }
}

int pick_threads(int want, int jobs) {
    int n = want > 0 ? want : int(std::min(8u, std::max(1u, codec_rt::thread::hardware_concurrency())));
    return std::clamp(n, 1, std::max(1, jobs));
}

// Runs fn(0..jobs-1) on up to `threads` threads; the first exception is passed on.
template <typename F>
void run_jobs(int jobs, int threads, F&& fn) {
    std::atomic<int> next{0};
    std::exception_ptr err;
    std::atomic<bool> failed{false};
    auto work = [&]() {
        for (int j; (j = next.fetch_add(1)) < jobs;) {
            if (failed.load()) return;
            try { fn(j); } catch (...) { if (!failed.exchange(true)) err = std::current_exception(); }
        }
    };
    std::vector<codec_rt::thread> pool;
    try { for (int i = 1; i < threads; ++i) pool.emplace_back(work); } catch (...) {} // fewer threads is fine
    work();
    for (auto& t : pool) t.join();
    if (err) std::rethrow_exception(err);
}

inline int stripe_row(int H, int n, int i) { return int(int64_t(H) * i / n); }

} // namespace

Info read_info(const uint8_t* b, size_t len) {
    if (!b || len < HEADER || std::memcmp(b, MAGIC, 4) != 0) throw std::runtime_error("Not a UHB1 stream");
    Info f;
    f.channels = b[4]; f.depth = b[5];
    f.fast = (b[6] & 1) != 0;
    f.stripes = b[7] + 1;
    const uint32_t h = get_u32(b + 8), w = get_u32(b + 12);
    if (f.channels < 1 || f.channels > 4 || f.depth < 8 || f.depth > 16) throw std::runtime_error("UHB1: bad channel count or depth");
    if ((b[6] & ~1) != 0 || b[17] || b[18] || b[19]) throw std::runtime_error("UHB1: made by a newer version");
    if (h == 0 || w == 0 || h > uint32_t(MAX_DIM) || w > uint32_t(MAX_DIM) || uint64_t(h) * w > MAX_PIXELS)
        throw std::runtime_error("UHB1: image size out of bounds");
    if (uint32_t(f.stripes) > h) throw std::runtime_error("UHB1: bad stripe count");
    if (b[16] >> f.channels) throw std::runtime_error("UHB1: bad value map flags");
    f.H = int(h); f.W = int(w);
    return f;
}

std::vector<uint8_t> encode(const uint16_t* px, int H, int W, int nc, int depth, const EncodeOptions& opt) {
    if (!px || H <= 0 || W <= 0 || H > MAX_DIM || W > MAX_DIM || uint64_t(H) * uint64_t(W) > MAX_PIXELS)
        throw std::invalid_argument("Image size out of bounds");
    if (nc < 1 || nc > 4 || depth < 8 || depth > 16) throw std::invalid_argument("Need 1-4 channels of 8-16 bits");
    const size_t np = size_t(H) * size_t(W);
    const uint32_t range = 1u << depth;
    int stripes = opt.stripes > 0 ? opt.stripes : int(std::min<size_t>(8, np / (512 * 1024)));
    stripes = std::clamp(stripes, 1, std::min(H, MAX_STRIPES));

    int maxv[4] = {};
    std::vector<uint16_t> remap[4];
    std::vector<uint8_t> maps;
    int map_flags = 0;
    for (int c = 0; c < nc; ++c) {
        std::vector<uint8_t> used(range, 0);
        for (size_t i = 0; i < np; ++i) {
            const uint32_t v = px[i * size_t(nc) + size_t(c)];
            if (v >= range) throw std::invalid_argument("Sample is larger than the bit depth allows");
            used[v] = 1;
        }
        uint32_t cnt = 0;
        for (uint8_t u : used) cnt += u;
        maxv[c] = int(range) - 1;
        // gaps only mean something when there are clearly more samples than values
        if (cnt > 1 && (cnt > range / 4 * 3 || np < size_t(cnt) * 8)) continue;
        map_flags |= 1 << c;
        maxv[c] = int(cnt) - 1;
        remap[c].resize(range);
        uint16_t id = 0;
        for (uint32_t v = 0; v < range; ++v) { remap[c][v] = id; id = uint16_t(id + used[v]); }
        Enc rc;
        code_map(rc, used);
        rc.finish();
        put_u32(maps, uint32_t(rc.out.size()));
        maps.insert(maps.end(), rc.out.begin(), rc.out.end());
    }
    std::vector<uint16_t> mapped;
    if (map_flags) {
        mapped.assign(px, px + np * size_t(nc));
        for (int c = 0; c < nc; ++c) {
            if (remap[c].empty()) continue;
            for (size_t i = size_t(c); i < mapped.size(); i += size_t(nc)) mapped[i] = remap[c][mapped[i]];
        }
        px = mapped.data();
    }

    std::vector<std::vector<uint8_t>> parts(static_cast<size_t>(stripes));
    run_jobs(stripes, pick_threads(opt.threads, stripes), [&](int s) {
        Enc rc;
        code_stripe(rc, px, W, stripe_row(H, stripes, s), stripe_row(H, stripes, s + 1), nc, maxv, opt.fast);
        rc.finish();
        parts[size_t(s)] = std::move(rc.out);
    });

    std::vector<uint8_t> out(MAGIC, MAGIC + 4);
    out.push_back(uint8_t(nc));
    out.push_back(uint8_t(depth));
    out.push_back(opt.fast ? 1 : 0);
    out.push_back(uint8_t(stripes - 1));
    put_u32(out, uint32_t(H));
    put_u32(out, uint32_t(W));
    out.push_back(uint8_t(map_flags));
    out.insert(out.end(), 3, 0);
    out.insert(out.end(), maps.begin(), maps.end());
    for (const auto& p : parts) {
        if (p.size() > 0xFFFFFFFFu) throw std::runtime_error("UHB1 stripe too large");
        put_u32(out, uint32_t(p.size()));
    }
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
    return out;
}

std::vector<uint16_t> decode(const uint8_t* blob, size_t len, Info& f, int threads) {
    f = read_info(blob, len);
    const uint32_t range = 1u << f.depth;
    const size_t np = size_t(f.H) * size_t(f.W), nc = size_t(f.channels);
    size_t pos = HEADER;
    auto take = [&](size_t n) {
        if (n > len - pos) throw std::runtime_error("UHB1 stream is truncated");
        const uint8_t* p = blob + pos;
        pos += n;
        return p;
    };
    int maxv[4] = {};
    std::vector<uint16_t> values[4];
    size_t coded = 0;
    for (size_t c = 0; c < nc; ++c) {
        maxv[c] = int(range) - 1;
        if (blob[16] >> c & 1) {
            const size_t n = get_u32(take(4));
            Dec rc(take(n), n);
            std::vector<uint8_t> used(range, 0);
            code_map(rc, used);
            for (uint32_t v = 0; v < range; ++v) if (used[v]) values[c].push_back(uint16_t(v));
            if (values[c].empty()) throw std::runtime_error("UHB1: empty value map");
            maxv[c] = int(values[c].size()) - 1;
        }
        coded += maxv[c] > 0;
    }
    // every coded sample costs at least 0.0005 bits, so a tiny file cannot claim a huge image
    if (np * coded / 20000 > len) throw std::runtime_error("UHB1 stream is truncated");
    const uint8_t* tab = take(size_t(f.stripes) * 4);
    std::vector<std::pair<const uint8_t*, size_t>> parts;
    for (int s = 0; s < f.stripes; ++s) {
        const size_t n = get_u32(tab + s * 4);
        const uint8_t* p = take(n);
        parts.emplace_back(p, n);
    }
    std::vector<uint16_t> px(np * nc);
    run_jobs(f.stripes, pick_threads(threads, f.stripes), [&](int s) {
        const int y0 = stripe_row(f.H, f.stripes, s), y1 = stripe_row(f.H, f.stripes, s + 1);
        Dec rc(parts[size_t(s)].first, parts[size_t(s)].second);
        code_stripe(rc, px.data(), f.W, y0, y1, f.channels, maxv, f.fast);
        for (size_t c = 0; c < nc; ++c) {
            if (values[c].empty()) continue;
            uint16_t* q = px.data() + size_t(y0) * size_t(f.W) * nc + c;
            for (size_t i = size_t(y1 - y0) * size_t(f.W); i; --i, q += nc) *q = values[c][*q];
        }
    });
    return px;
}

} // namespace codec_hbd
