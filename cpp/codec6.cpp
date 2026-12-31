#include "codec6.hpp"
#include "codec6_pipeline.hpp"
#include "codec6_ctx.hpp"
#include "codec_ll.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace codec6 {
namespace {

// Encoder tuning
constexpr double LAMBDA_K = 0.065, LAMBDA_K_PSNR = 0.08;  // lambda = LAMBDA_K * Q^2
constexpr double AQ_STRENGTH = 0.38;    // octaves of quantizer step per unit of activity
constexpr double MASK_P = 0.5;          // octaves of lambda per unit of activity
constexpr double MASK_CLAMP = 1.5;
constexpr double Q_SCALE = 0.75;        // keeps the visual quality of a given Q close to PSNR tuning despite the matrix
constexpr int QM_LUMA = 23, QM_CHROMA = 28, CHROMA_Q = 58;  // header units, see struct Header

struct PlaneParams {
    int pid = 0;
    int minN = 4;
    uint16_t tools = 0;
    double Q = 12.0;                  // base step of the plane
    std::vector<float> step[11];      // dequantizer step per coefficient, by scan id
    // Encoder only
    int ntx = 3;
    int nfull = 2;
    float limit2 = 1.15f, limit3 = 1.25f;  // the second and later modes are tried up to this multiple of the best rough score
    double lam = 0.0;
    std::vector<float> qn[11];        // Q / step
    QuantParams qp;
    const float* act8 = nullptr;      // activity of each 8x8 luma block, for the masking lambda (null = off)
    int act8_stride = 0;
    double avg_act = 0.0;

    bool has(uint16_t t) const { return (BUILD_TOOLS & t) != 0 && (tools & t) != 0; }
};

constexpr int AQ_MAX_DQP = 12;
// Exact 2^(dqp/12.0) LUT for dqp in [-12, +12] (deterministic across GCC/Clang/libm)
constexpr double AQ_SCALE_LUT[2 * AQ_MAX_DQP + 1] = {
    0.5, 0.52973154717964765, 0.56123102415468651, 0.59460355750136051, 0.6299605249474366,
    0.66741992708501718, 0.70710678118654757, 0.74915353843834076, 0.79370052598409979, 0.8408964152537145,
    0.89089871814033927, 0.94387431268169353, 1.0, 1.0594630943592953, 1.122462048309373,
    1.189207115002721, 1.2599210498948732, 1.3348398541700344, 1.4142135623730951, 1.4983070768766815,
    1.5874010519681994, 1.681792830507429, 1.7817974362806785, 1.8877486253633868, 2.0
};

inline double aq_dqp_scale(int8_t dqp) {
    int idx = int(dqp);
    if (idx == 0) return 1.0;
    if (idx < -AQ_MAX_DQP) idx = -AQ_MAX_DQP;
    else if (idx > AQ_MAX_DQP) idx = AQ_MAX_DQP;
    return AQ_SCALE_LUT[idx + AQ_MAX_DQP];
}

// Activity 0.5*log2(var + 4) of every 8x8 luma block (padded plane) and a delta-QP map (1/12 octave) that
// follows the mean activity of each CTU: busy areas hide more error than flat ones.
inline std::vector<int8_t> build_aq_map(const Plane& src, int H, int W,
                                        std::vector<float>& act8, double& avg_act) {
    const int Hp = src.H, Wp = src.W, nh = Hp / 8, nw = Wp / 8, n_rows = Hp / 64, n_cols = Wp / 64;
    act8.resize(size_t(nh) * nw);
    for (int by = 0; by < nh; ++by) {
        for (int bx = 0; bx < nw; ++bx) {
            double s1 = 0.0, s2 = 0.0;
            for (int r = 0; r < 8; ++r) {
                const float* p = src.at(by * 8 + r, bx * 8);
                for (int c = 0; c < 8; ++c) { s1 += p[c]; s2 += double(p[c]) * p[c]; }
            }
            const double m = s1 / 64.0, var = std::max(0.0, s2 / 64.0 - m * m);
            act8[size_t(by) * nw + bx] = float(0.5 * fixed_log2(var + 4.0));
        }
    }
    std::vector<double> act(size_t(n_rows) * n_cols, 0.0);
    double sum = 0.0;
    const int vh = (H + 7) / 8, vw = (W + 7) / 8;
    for (int ry = 0; ry < n_rows; ++ry) {
        for (int cx = 0; cx < n_cols; ++cx) {
            double s = 0.0; int n = 0;
            for (int by = ry * 8; by < std::min(ry * 8 + 8, vh); ++by)
                for (int bx = cx * 8; bx < std::min(cx * 8 + 8, vw); ++bx) { s += act8[size_t(by) * nw + bx]; ++n; }
            act[size_t(ry) * n_cols + cx] = s / n;
            sum += s / n;
        }
    }
    avg_act = sum / double(act.size());
    std::vector<int8_t> dqp(act.size());
    for (size_t i = 0; i < act.size(); ++i) {
        const int q = int(std::llround(12.0 * AQ_STRENGTH * (act[i] - avg_act)));
        dqp[i] = int8_t(std::max(-AQ_MAX_DQP, std::min(AQ_MAX_DQP, q)));
    }
    return dqp;
}

// Start state of the context models for a plane with base step Q.
inline std::vector<Prob> initial_contexts(double Q) {
    const uint8_t* start = CTX_START[Q < 8.5 ? 0 : (Q < 17.0 ? 1 : (Q < 34.0 ? 2 : 3))];
    std::vector<Prob> P(NCTX);
    for (int i = 0; i < NCTX; ++i) P[i] = {uint16_t(start[i] * 128), uint16_t(start[i] * 128), CTX_START_COUNT};
    return P;
}

inline int band_count(int ctu_rows, uint16_t tools) {
    return (tools & TOOL_WPP) ? ctu_rows : (ctu_rows + BAND_ROWS - 1) / BAND_ROWS;
}

// Marks a block as decoded with mode m in the block map.
inline void set_map(uint8_t* mp, int ms, int Hb, int Wb, int m) {
    for (int r = 0; r < Hb / MAP_UNIT; ++r) std::memset(mp + r * ms, m < NINTRA ? m + 1 : 1, size_t(Wb / MAP_UNIT));
}

// The most likely modes from the neighbours of a block.
inline void likely_modes(const uint8_t* mp, int ms, int y, int x, int Hb, int Wb, int mpm[3]) {
    const int a = x > 0 ? mp[(Hb / MAP_UNIT - 1) * ms - 1] - 1 : 0, b = y > 0 ? mp[Wb / MAP_UNIT - 1 - ms] - 1 : 0;
    mpm_fill(std::max(a, 0), std::max(b, 0), mpm);
}

inline int rect_scan(int lv, bool vert) { return (vert ? 5 : 6) + (lv - 1) * 2; }

// Everything the decoder needs besides the coefficient bands.
struct SideInfo {
    struct Plane {
        int H = 0, W = 0;               // padded size
        std::vector<uint8_t> cdef, alf; // flags per 32x32 and 64x64 block
        uint8_t alf_use[18]{};          // classes with a filter
        std::vector<int32_t> alf_wq;    // 18 filters
    };
    Plane p[3];
    std::vector<int8_t> dqp;            // per luma CTU
};

struct SideWriter {
    EncState st;
    void bit(Prob* P, int i, uint8_t& v) { st.bit(P, i, v); }
    void sint(Prob* P, int base, int32_t& v) { st.e_sint(P, base, v); }
};

struct SideReader {
    DecState st;
    void bit(Prob* P, int i, uint8_t& v) { v = uint8_t(st.bit(P, i)); }
    void sint(Prob* P, int base, int32_t& v) { v = st.d_sint(P, base); }
};

// One function for both directions, so they cannot drift apart.
template <class Coder>
void code_side_info(Coder& c, SideInfo& s, uint16_t tools) {
    std::vector<Prob> ctx(192);
    Prob* P = ctx.data();
    auto flags = [&](std::vector<uint8_t>& f, int rows, int cols, int base) {
        f.resize(size_t(rows) * cols);
        for (int r = 0; r < rows; ++r)
            for (int x = 0; x < cols; ++x) {
                uint8_t* v = &f[size_t(r) * cols + x];
                c.bit(P, base + (x > 0 ? v[-1] : 0) + (r > 0 ? v[-cols] : 0), *v);
            }
    };
    if (tools & TOOL_AQ) {
        const int rows = s.p[0].H / 64, cols = s.p[0].W / 64;
        s.dqp.resize(size_t(rows) * cols);
        for (int r = 0; r < rows; ++r)
            for (int x = 0; x < cols; ++x) {
                int8_t* v = &s.dqp[size_t(r) * cols + x];
                const int l = x > 0 ? v[-1] : (r > 0 ? v[-cols] : 0), t = r > 0 ? v[-cols] : l;
                const int pred = (l + t) >> 1;
                int32_t d = *v - pred;
                c.sint(P, 128, d);
                if (d < -2 * AQ_MAX_DQP || d > 2 * AQ_MAX_DQP || std::abs(pred + d) > AQ_MAX_DQP)
                    throw std::invalid_argument("Invalid V6 quantizer map");
                *v = int8_t(pred + d);
            }
    }
    for (int pid = 0; pid < 3; ++pid) {
        SideInfo::Plane& p = s.p[pid];
        if (tools & TOOL_CDEF) flags(p.cdef, p.H / 32, p.W / 32, pid * 3);
        if (!(tools & TOOL_ALF)) continue;
        const int nf = pid == 0 ? 12 : 6;
        p.alf_wq.resize(size_t(18) * nf);
        uint8_t any = 0;
        for (uint8_t u : p.alf_use) any |= u;
        c.bit(P, 18 + pid, any);
        if (!any) { p.alf.assign(size_t(p.H / 64) * (p.W / 64), 0); continue; }
        for (int k = 0; k < 18; ++k) {
            c.bit(P, 21 + pid, p.alf_use[k]);
            if (p.alf_use[k])
                for (int j = 0; j < nf; ++j) c.sint(P, 24 + pid * 20, p.alf_wq[size_t(k) * nf + j]);
        }
        flags(p.alf, p.H / 64, p.W / 64, 9 + pid * 3);
    }
}

// ================================================================ Encoder: block search

struct EncScratch {
    uint8_t node_split[341]{};
    int16_t node_m[341]{};
    uint8_t node_tx[341]{};
    int8_t node_cfa[341]{};
    int32_t node_L[341]{};
    double node_J[341]{};
    int32_t qpool[5][64][64]{};
    alignas(32) float rbpool[5][64][64]{};
    int16_t bt_m[341][2]{};
    int32_t bt_L[341][2]{};
    alignas(32) float bt_rec0[32][32]{}, bt_rec_b[32][32]{}, rb_tmp[32][32]{};
    uint8_t bt_map0[8][8]{};
    int32_t bt_qtmp[2][32][32]{};
    int32_t bt_qb[32][32]{};

    alignas(32) float P[NINTRA * 64 * 64]{};  // predictions of all modes for the current block
    alignas(32) float cfl[4096]{}, res[4096]{}, cbuf[4096]{}, tmp[4096]{}, fold[4096]{}, scaled[4096]{};
    alignas(32) float tf[2][4096]{};          // residual after the vertical DCT-II and DST-VII
    alignas(32) float cs[4][4096]{};          // coefficients of the four transforms
    alignas(32) int32_t qtmp[4096]{}, qtmp0[4096]{};
    int32_t nz_idx[4096]{};
    uint16_t A[66 * CTX_STRIDE]{};            // contexts of the coefficient coder, zero between calls
    Refs refs;
    int mpm[3]{};
    float mb[NINTRA]{}, scr[NINTRA]{}, rk[NINTRA - 3]{};
    std::vector<float> costs = std::vector<float>(size_t(2) * NCTX);
};

// What the search of one CTU works on. y counts from the top of the band, y_off is the row of that top.
struct CtuEnc {
    const PlaneParams& pp;
    EncScratch& S;
    const float *C;             // costs of the contexts
    const float *src; float* rec; const float* lds; int stride;  // at the top left of the band
    uint8_t* map; int ms;
    int H, W, y_off;
    double q_scale;

    ptrdiff_t at(int y, int x) const { return ptrdiff_t(y) * stride + x; }
    uint8_t* map_at(int y, int x) const { return map + ptrdiff_t(y / MAP_UNIT) * ms + x / MAP_UNIT; }
};

// Lambda factor of a block for SSIM-like masking: 2^(MASK_P * (block activity - frame mean)), relative to
// what the CTU's delta-QP already applies.
inline double masking_lambda(const PlaneParams& pp, int y, int x, int Hb, int Wb, double q_scale2) {
    if (!pp.act8) return 1.0;
    const int y0 = y >> 3, x0 = x >> 3, y1 = (y + Hb - 1) >> 3, x1 = (x + Wb - 1) >> 3;
    double s = 0.0;
    for (int r = y0; r <= y1; ++r)
        for (int c = x0; c <= x1; ++c) s += pp.act8[size_t(r) * pp.act8_stride + c];
    s /= double((y1 - y0 + 1) * (x1 - x0 + 1));
    const double e = MASK_P * (s - pp.avg_act) - fixed_log2(q_scale2);
    return fixed_exp2(std::max(-MASK_CLAMP, std::min(MASK_CLAMP, e)));
}

struct LeafRes { double J; int m; int tx; int cfa; int Lpos; };

// Fills list with up to want transforms by ascending L1 norm; ones clearly worse than DCT-II are left out.
inline int pick_tx(const float cs[4][4096], int n, int want, int list[4]) {
    float sc[4];
    for (int t = 0; t < 4; ++t) {
        F8 a{};
        for (int k = 0; k < n; k += 8) a += vabs(load<F8>(cs[t] + k));
        sc[t] = hsum(a);
    }
    const float lim = 1.04f * sc[0];
    int nt = 0;
    for (int k = 0; k < want; ++k) {
        int bt = -1;
        for (int t = 0; t < 4; ++t)
            if (sc[t] < 1e30f && (t == 0 || sc[t] <= lim) && (bt < 0 || sc[t] < sc[bt])) bt = t;
        if (bt < 0) break;
        list[nt++] = bt;
        sc[bt] = 1e30f;
    }
    return nt;
}

inline void copy_q(const int32_t* q, int32_t* out, int os, int Hb, int Wb) {
    for (int r = 0; r < Hb; ++r) std::memcpy(out + ptrdiff_t(r) * os, q + r * Wb, size_t(Wb) * sizeof(int32_t));
}

// State shared by the parts of the evaluation of one block.
struct BlockEval {
    const CtuEnc& E;
    EncScratch& S = E.S;
    const PlaneParams& pp = E.pp;
    const int y, x, Hb, Wb, scan, si, prev_cbf;
    int32_t* const qo;    // best levels
    const int qos;
    const int n = Hb * Wb;
    const double q_scale2 = E.q_scale * E.q_scale;
    const double lam_mod = masking_lambda(pp, E.y_off + y, x, Hb, Wb, q_scale2), lam_eff = pp.lam * q_scale2 * lam_mod;
    const float inv_qs = float(1.0 / E.q_scale);
    LeafRes best{1e30, 0, 0, 0, -1};

    // Levels, last position and distortion for the coefficients cs
    int quantize(const float* cs, int32_t* q, double& dist) {
        float d;
        const int L = rdoq(cs, pp.qn[scan].data(), inv_qs, pp.qp, n, scan, float(lam_mod), q, S.scaled, S.nz_idx, &d);
        dist = d * q_scale2;
        return L;
    }
    // Keeps the candidate if it is the best so far. side: bits besides the coefficients
    void offer(const int32_t* q, int L, double dist, double side, int m, int tx, int cfa) {
        if (dist + lam_eff * side >= best.J) return;
        const double max_b = best.J < 1e29 ? (best.J - dist) / lam_eff - side + 1e-4 : 1e30;
        const double J = dist + lam_eff * (c_coefs(E.C, q, scan, pp.pid, si, L, prev_cbf, S.A, float(max_b)) + side);
        if (J >= best.J) return;
        best = {J, m, tx, cfa, L};
        copy_q(q, qo, qos, Hb, Wb);
    }
};

inline void eval_screen(BlockEval& B, float* rb, int rbs, double sp0);

// Finds the best coding of one block: levels in qo, reconstruction in rb. Square blocks (nfull > 0) try more
// modes than the halves of a binary split, all transforms, chroma from luma and the screen content tools.
inline LeafRes eval_block(const CtuEnc& E, int y, int x, int Hb, int Wb, int scan, int si, bool square, int prev_cbf,
                          int32_t* qo, int qos, float* rb, int rbs) {
    BlockEval B{.E = E, .y = y, .x = x, .Hb = Hb, .Wb = Wb, .scan = scan, .si = si, .prev_cbf = prev_cbf, .qo = qo, .qos = qos};
    const PlaneParams& pp = E.pp;
    EncScratch& S = E.S;
    const float* C = E.C;
    Refs& R = S.refs;
    const int n = B.n;
    const float* src = E.src + E.at(y, x);
    const double lam_eff = B.lam_eff;
    // Below this residual energy every coefficient is certain to quantize to 0 (Parseval)
    const double zt = 0.5 * (pp.Q + pp.qp.lam_dR[1] * B.lam_mod / pp.Q) * E.q_scale;

    R.fine = pp.has(TOOL_FINE);
    fill_refs(R, E.rec + E.at(y, x), E.stride, E.map_at(y, x), E.ms, y, x, Hb, Wb, E.W);
    R.smooth(); R.reverse(false); R.reverse(true);
    likely_modes(E.map_at(y, x), E.ms, y, x, Hb, Wb, S.mpm);
    mode_costs(C, pp.pid, S.mpm, S.rk, S.mb);
    double sp0 = 0.0;
    if (square) {
        if (pp.pid > 0) sp0 += c_bit(C, O_SP + pp.pid * 5 + si, 0);
        if (pp.has(TOOL_SCC) && (Hb == 8 || Hb == 16)) sp0 += c_bit(C, O_SCC + pp.pid * 5 + si, 0);
    }
    const bool mts = pp.has(TOOL_MTS) && Hb <= TXMAX && Wb <= TXMAX;

    // Rough mode search: DC, planar, Paeth, MPMs, every 4th angle, then closer around the best angle
    const float sq_lam = float(std::sqrt(lam_eff));
    std::fill_n(S.scr, NINTRA, 1e29f);
    const auto score = [&](int m) {
        if (S.scr[m] < 1e28f) return;
        predict(R, m, si, Hb, Wb, S.P + m * n);
        S.scr[m] = satd(src, E.stride, S.P + m * n, Wb, Hb, Wb) + sq_lam * (float(sp0) + S.mb[m]);
    };
    for (int m : {0, 1, 2}) score(m);
    for (int m : S.mpm) score(m);
    int best_angle = 3;
    const auto angle = [&](int m) {
        if (m < 3 || m >= NINTRA) return;
        score(m);
        if (S.scr[m] < S.scr[best_angle]) best_angle = m;
    };
    for (int m = 3; m < NINTRA; m += 4) angle(m);
    for (int step : {2, 1}) {
        const int b = best_angle;
        angle(b - step);
        angle(b + step);
    }

    // Candidates: the best by that score, then the likely modes
    int order[8], nc = 0;
    uint64_t used = 0;
    for (int k = 0; k < (square ? pp.nfull : 1); ++k) {
        int bi = -1;
        for (int m = 0; m < NINTRA; ++m)
            if (!(used >> m & 1) && S.scr[m] < 1e28f && (bi < 0 || S.scr[m] < S.scr[bi])) bi = m;
        if (bi >= 0) { used |= 1ull << bi; order[nc++] = bi; }
    }
    for (int m : S.mpm) if (!(used >> m & 1)) { used |= 1ull << m; order[nc++] = m; }

    const bool try_tx = square && mts && pp.ntx > 1;
    const auto transforms = [&](int t) {  // needs S.tf[t & 1]
        fwd_rows(S.tf[t & 1], S.cs[t], Hb, Wb, t >> 1);
    };
    for (int ci = 0; ci < nc; ++ci) {
        const int m = order[ci];
        if (ci > 0 && S.scr[m] > (ci == 1 ? pp.limit2 : pp.limit3) * S.scr[order[0]]) continue;
        const double ssd = residual(src, E.stride, S.P + m * n, S.res, Hb, Wb), mb = sp0 + S.mb[m];
        const auto tx_bits = [&](int t) { return mts ? double(c_tx(C, pp.pid, si, m, t)) : 0.0; };
        if (ssd <= zt * zt) {
            std::memset(S.qtmp0, 0, size_t(n) * sizeof(int32_t));
            B.offer(S.qtmp0, -1, ssd, mb + tx_bits(0), m, 0, 0);
            continue;
        }
        fwd_cols(S.res, S.tf[0], S.fold, Hb, Wb, 0);
        transforms(0);
        double dist0;
        const int L0 = B.quantize(S.cs[0], S.qtmp0, dist0);
        int list[4] = {0}, nt = 1;
        if (try_tx && !((L0 < 0 && (dist0 < 3.0 * lam_eff || ci >= 1)) || dist0 + lam_eff * mb > 1.1 * B.best.J)) {
            fwd_cols(S.res, S.tf[1], S.fold, Hb, Wb, 1);
            for (int t : {1, 2, 3}) transforms(t);
            nt = pick_tx(S.cs, n, ci >= 2 ? std::min(pp.ntx, 2) : pp.ntx, list);
        }
        for (int i = 0; i < nt; ++i) {
            const int t = list[i];
            if (t == 0) { B.offer(S.qtmp0, L0, dist0, mb + tx_bits(0), m, 0, 0); continue; }
            double dist;
            const int L = B.quantize(S.cs[t], S.qtmp, dist);
            B.offer(S.qtmp, L, dist, mb + tx_bits(t), m, t, 0);
        }
    }

    // Chroma from luma: DC plus a multiple of the luma detail
    const float* lum = E.lds ? E.lds + E.at(y, x) : nullptr;
    const float lmean = square && pp.pid > 0 ? cfl_mean(lum, E.stride, y, x, Hb) : 0.0f;
    const auto cfl_pred = [&](int k) {
        const float alpha = float(k) * 0.0625f;
        for (int r = 0; r < Hb; ++r) {
            const float* l = lum + ptrdiff_t(r) * E.stride;
            for (int c = 0; c < Wb; ++c) S.cfl[r * Wb + c] = R.dc + alpha * (l[c] - lmean);
        }
    };
    if (square && pp.pid > 0) {
        F4 dv{}, nv{};
        for (int r = 0; r < Hb; ++r)
            for (int c = 0; c < Wb; c += 4) {
                const F4 a = load<F4>(lum + ptrdiff_t(r) * E.stride + c) - lmean;
                dv += a * a;
                nv += a * (load<F4>(src + ptrdiff_t(r) * E.stride + c) - R.dc);
            }
        const double den = hsum(dv), num = hsum(nv);
        if (den > 1e-6) {
            constexpr int kmax = 32;
            const int k0 = int(std::llround(std::max(-double(kmax), std::min(double(kmax), 16.0 * num / den))));
            const double sp1 = c_bit(C, O_SP + pp.pid * 5 + si, 1);
            for (int dk : {0, -1, 1}) {
                const int k = k0 + dk;
                if (k < -kmax || k > kmax || k == 0) continue;
                cfl_pred(k);
                residual(src, E.stride, S.cfl, S.res, Hb, Wb);
                fwd_cols(S.res, S.tf[0], S.fold, Hb, Wb, 0);
                transforms(0);
                int list[4] = {0}, nt = 1;
                if (try_tx) {
                    fwd_cols(S.res, S.tf[1], S.fold, Hb, Wb, 1);
                    for (int t : {1, 2, 3}) transforms(t);
                    pick_tx(S.cs, n, 1, list);
                    if (list[0] != 0) { list[1] = 0; nt = 2; }
                }
                const double side = sp1 + c_sint(C, O_CFA + pp.pid * 17, k);
                for (int i = 0; i < nt; ++i) {
                    double dist;
                    const int L = B.quantize(S.cs[list[i]], S.qtmp, dist);
                    B.offer(S.qtmp, L, dist, side + (mts ? c_tx(C, pp.pid, si, CFL, list[i]) : 0.0f), CFL, list[i], k);
                }
            }
        }
    }
    if (square && pp.has(TOOL_SCC) && (Hb == 8 || Hb == 16))
        eval_screen(B, rb, rbs, pp.pid > 0 ? c_bit(C, O_SP + pp.pid * 5 + si, 0) : 0.0);

    LeafRes best = B.best;
    if (best.m != IBC_MODE && best.m != PAL_MODE) {
        const float* pred = S.P + best.m * n;
        if (best.m == CFL) { cfl_pred(best.cfa); pred = S.cfl; }
        int nr = 0, ncol = 0;
        if (best.Lpos >= 0) {
            const float* st = pp.step[scan].data();
            const float qs = float(E.q_scale);
            const ScanPos& z = tbl().SCAN[scan][size_t(best.Lpos)];
            nr = std::min(Hb, z.r + z.c + 1); ncol = std::min(Wb, z.r + z.c + 1);
            std::memset(S.cbuf, 0, size_t(n) * sizeof(float));
            for (int r = 0; r < nr; ++r)
                for (int c = 0; c < ncol; ++c) S.cbuf[r * Wb + c] = float(qo[ptrdiff_t(r) * qos + c]) * (st[r * Wb + c] * qs);
            inv_tx(S.cbuf, nr, ncol, S.res, S.tmp, Hb, Wb, best.tx);
        }
        for (int r = 0; r < Hb; ++r) {
            const float *p = pred + r * Wb, *d = S.res + r * Wb;
            float* o = rb + ptrdiff_t(r) * rbs;
            if (nr == 0) std::memcpy(o, p, size_t(Wb) * sizeof(float));
            else for (int c = 0; c < Wb; ++c) o[c] = p[c] + d[c];
        }
    }
    best.J /= B.lam_mod;  // back to a common scale so that tree levels compare fairly
    return best;
}

// Bits of the palette index iv with left and upper neighbours li and ti: calls bit(context, value).
template <class F>
inline void palette_bits(int pid, int colours, int iv, int li, int ti, F bit) {
    const int eq = O_PAL_EQ + pid * 4, ix = O_PAL_IDX + pid * 4;
    if (iv == li || iv == ti) {
        bit(eq, 1);
        if (li != ti) bit(eq + 1, iv == ti ? 1 : 0);
        return;
    }
    bit(eq, 0);
    if (colours == 3) {
        bit(ix, iv >= 1 ? 1 : 0);
        if (iv >= 1) bit(ix + 1, iv == 2 ? 1 : 0);
    } else if (colours == 4) {
        bit(ix, iv >= 2 ? 1 : 0);
        bit(ix + 1, iv & 1);
    }
}

// Block copy and palette for screen content. The motion vector goes to the first two levels; a palette
// block keeps its indices in the low 2 bits and the colours of the palette above them.
inline void eval_screen(BlockEval& B, float* rb, int rbs, double sp0) {
    const CtuEnc& E = B.E;
    const PlaneParams& pp = E.pp;
    const float* C = E.C;
    const int y = B.y, x = B.x, N = B.Hb, pid = pp.pid;
    const float* src = E.src + E.at(y, x);
    const double scc1 = sp0 + c_bit(C, O_SCC + pid * 5 + B.si, 1);
    const int y_ctu = y / 64 * 64, x_ctu = x / 64 * 64;
    double best_ssd = 1e30;
    int dvy = 0, dvx = 0;
    for (int i = 0; i < 52; ++i) {
        int dy = 0, dx = 0;
        if (i == 0) dx = -N;
        else if (i == 1) dx = -2 * N;
        else if (i == 2) dy = -N;
        else if (i == 3) { dy = -N; dx = -N; }
        else if (i < 28) dx = -2 * (i - 3);
        else dy = -2 * (i - 27);
        const int yy = y + dy, xx = x + dx;
        if (yy < 0 || xx < 0 || yy + N > E.H || xx + N > E.W) continue;
        if (!((yy + N <= y_ctu && xx + N <= x_ctu + 64) || (yy >= y_ctu && yy + N <= y + N && xx + N <= x))) continue;
        if (!*E.map_at(yy, xx) || !*E.map_at(yy + N - 1, xx + N - 1)) continue;
        const float* ref = E.rec + E.at(yy, xx);
        double ssd = 0.0;
        for (int r = 0; r < N && ssd < best_ssd; ++r) {
            F8 a{};
            for (int c = 0; c < N; c += 8) {
                const F8 d = load<F8>(src + ptrdiff_t(r) * E.stride + c) - load<F8>(ref + ptrdiff_t(r) * E.stride + c);
                a += d * d;
            }
            ssd += hsum(a);
        }
        if (ssd < best_ssd) { best_ssd = ssd; dvy = dy; dvx = dx; }
    }
    if (best_ssd < B.best.J) {
        const double J = best_ssd + B.lam_eff * (scc1 + c_bit(C, O_SCC_T + pid * 5 + B.si, 0) +
                                                 c_sint(C, O_IBC_DY + pid * 20, dvy) + c_sint(C, O_IBC_DX + pid * 20, dvx));
        if (J < B.best.J) {
            B.best = {J, IBC_MODE, 0, 0, -1};
            B.qo[0] = dvy; B.qo[1] = dvx;
            for (int r = 0; r < N; ++r) std::memcpy(rb + ptrdiff_t(r) * rbs, E.rec + E.at(y + dvy + r, x + dvx), size_t(N) * sizeof(float));
        }
    }

    // Colours that differ by more than a part of the quantizer step
    const int qstep = std::max(2, int(std::llround(pp.Q * E.q_scale * 0.75)));
    int bins[4]{}, cnt[4]{}, pk = 0;
    double sums[4]{};
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c) {
            const double v = src[ptrdiff_t(r) * E.stride + c];
            const int q = int(std::llround(v / qstep)) * qstep;
            int j = 0;
            while (j < pk && bins[j] != q) ++j;
            if (j == 4) return;
            if (j == pk) bins[pk++] = q;
            sums[j] += v; ++cnt[j];
        }
    if (pk < 2) return;
    int pal[4]{};
    for (int j = 0; j < pk; ++j) pal[j] = std::max(-255, std::min(255, int(std::llround(sums[j] / cnt[j]))));
    std::sort(pal, pal + pk);
    const int uk = int(std::unique(pal, pal + pk) - pal);
    if (uk < 2) return;
    uint8_t idx[16][16];
    double ssd = 0.0;
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c) {
            const double v = src[ptrdiff_t(r) * E.stride + c];
            int bi = 0;
            for (int j = 1; j < uk; ++j) if (std::abs(v - pal[j]) < std::abs(v - pal[bi])) bi = j;
            idx[r][c] = uint8_t(bi);
            ssd += (v - pal[bi]) * (v - pal[bi]);
        }
    double bits = scc1 + c_bit(C, O_SCC_T + pid * 5 + B.si, 1) + c_bit(C, O_PAL_K + pid * 3, uk > 2 ? 1 : 0);
    if (uk > 2) bits += c_bit(C, O_PAL_K + pid * 3 + 1, uk == 4 ? 1 : 0);
    bits += c_sint(C, O_PAL_V + pid * 34, pal[0]);
    for (int j = 1; j < uk; ++j) bits += c_uint(C, O_PAL_V + pid * 34 + 17, pal[j] - pal[j - 1]);
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c)
            palette_bits(pid, uk, idx[r][c], c > 0 ? idx[r][c - 1] : 0, r > 0 ? idx[r - 1][c] : 0, [&](int i, int b) { bits += c_bit(C, i, b); });
    const double J = ssd + B.lam_eff * bits;
    if (J >= B.best.J) return;
    B.best = {J, PAL_MODE, 0, uk, -1};
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; ++c) {
            B.qo[ptrdiff_t(r) * B.qos + c] = idx[r][c];
            rb[ptrdiff_t(r) * rbs + c] = float(pal[idx[r][c]]);
        }
    for (int j = 0; j < uk; ++j) B.qo[j] = ((pal[j] + 512) << 4) | idx[0][j];
}

inline void copy_block(const float* s, int ss, float* d, int ds, int Hb, int Wb) {
    for (int r = 0; r < Hb; ++r) std::memcpy(d + ptrdiff_t(r) * ds, s + ptrdiff_t(r) * ss, size_t(Wb) * sizeof(float));
}

// Variance of a source block.
inline double block_var(const float* p, int stride, int N) {
    F4 s1{}, s2{};
    for (int r = 0; r < N; ++r)
        for (int c = 0; c < N; c += 4) { const F4 v = load<F4>(p + ptrdiff_t(r) * stride + c); s1 += v; s2 += v * v; }
    const double mean = hsum(s1) / double(N * N);
    return hsum(s2) / double(N * N) - mean * mean;
}

// Tries both binary splits of a 16x16 or 32x32 block whose best coding so far is in the plane.
inline void search_binary(const CtuEnc& E, int nid, int lv, int y, int x, int ly, int lx, int prev_cbf) {
    EncScratch& S = E.S;
    const PlaneParams& pp = E.pp;
    const double lam = pp.lam * (E.q_scale * E.q_scale);
    const int N = 64 >> lv, h = N >> 1, si = lv + 1, U = std::min(N, 32) / MAP_UNIT;
    float* rec = E.rec + E.at(y, x);
    uint8_t* map = E.map_at(y, x);
    copy_block(rec, E.stride, S.bt_rec0[0], 32, N, N);
    for (int r = 0; r < U; ++r) std::memcpy(S.bt_map0[r], map + r * E.ms, size_t(U));

    int best = 0;  // 0 = keep, 2 = horizontal, 3 = vertical
    const double base = lam * (c_bit(E.C, O_SPLIT + pp.pid * 4 + lv, 1) + c_bit(E.C, O_BT + pp.pid * 4 + lv, 1));
    for (int split : {2, 3}) {
        const bool vert = split == 3;
        const int Hb = vert ? N : h, Wb = vert ? h : N, y1 = vert ? y : y + h, x1 = vert ? x + h : x, scan = rect_scan(lv, vert);
        const double cost = base + lam * c_bit(E.C, O_BTD + pp.pid * 4 + lv, vert ? 1 : 0);
        const LeafRes a = eval_block(E, y, x, Hb, Wb, scan, si, false, prev_cbf, S.bt_qtmp[0][0], 32, S.rb_tmp[0], 32);
        if (a.J + cost >= S.node_J[nid]) continue;
        copy_block(S.rb_tmp[0], 32, rec, E.stride, Hb, Wb);
        set_map(map, E.ms, Hb, Wb, a.m);
        const LeafRes b = eval_block(E, y1, x1, Hb, Wb, scan, si, false, a.Lpos >= 0 ? 1 : 0, S.bt_qtmp[1][0], 32, S.rb_tmp[0], 32);
        if (a.J + b.J + cost >= S.node_J[nid]) continue;
        copy_block(S.rb_tmp[0], 32, E.rec + E.at(y1, x1), E.stride, Hb, Wb);
        copy_block(rec, E.stride, S.bt_rec_b[0], 32, N, N);
        best = split;
        S.node_J[nid] = a.J + b.J + cost;
        S.bt_m[nid][0] = int16_t(a.m); S.bt_L[nid][0] = a.Lpos;
        S.bt_m[nid][1] = int16_t(b.m); S.bt_L[nid][1] = b.Lpos;
        for (int k = 0; k < 2; ++k)
            for (int r = 0; r < Hb; ++r)
                std::memcpy(S.bt_qb[r + (k && !vert ? h : 0)] + (k && vert ? h : 0), S.bt_qtmp[k][r], size_t(Wb) * sizeof(int32_t));
    }
    if (best == 0) {
        copy_block(S.bt_rec0[0], 32, rec, E.stride, N, N);
        for (int r = 0; r < U; ++r) std::memcpy(map + r * E.ms, S.bt_map0[r], size_t(U));
        return;
    }
    S.node_split[nid] = uint8_t(best);
    copy_block(S.bt_rec_b[0], 32, rec, E.stride, N, N);
    const bool vert = best == 3;
    set_map(map, E.ms, vert ? N : h, vert ? h : N, S.bt_m[nid][0]);
    set_map(vert ? map + h / MAP_UNIT : map + h / MAP_UNIT * E.ms, E.ms, vert ? N : h, vert ? h : N, S.bt_m[nid][1]);
    for (int r = 0; r < N; ++r) std::memcpy(&S.qpool[lv][ly + r][lx], S.bt_qb[r], size_t(N) * sizeof(int32_t));
}

// Binary splits are tried if the cost of the block is this close to the cost of its four quarters
constexpr double BT_MIN = 0.93, BT_MAX = 1.15;
constexpr double SKIP_VAR = 4.0;  // 64x64 blocks with more variance than this times Q^2 are always split

// Chooses the splits of one CTU, smallest blocks last, and leaves its reconstruction in the plane.
inline void search_node(const CtuEnc& E, int nid, int lv, int y, int x, int ly, int lx, int prev_cbf) {
    EncScratch& S = E.S;
    const PlaneParams& pp = E.pp;
    const double lam = pp.lam * (E.q_scale * E.q_scale), Q = pp.Q * E.q_scale;
    const int N = 64 >> lv;
    float* rb = &S.rbpool[lv][ly][lx];
    const auto place = [&](int m) {
        copy_block(rb, 64, E.rec + E.at(y, x), E.stride, N, N);
        set_map(E.map_at(y, x), E.ms, N, N, m);
    };
    LeafRes l{1e30, 0, 0, 0, -1};
    bool empty = false;
    if (lv > 0 || block_var(E.src + E.at(y, x), E.stride, N) <= SKIP_VAR * Q * Q) {
        l = eval_block(E, y, x, N, N, lv, lv, true, prev_cbf, &S.qpool[lv][ly][lx], 64, rb, 64);
        S.node_split[nid] = 0;
        S.node_m[nid] = int16_t(l.m); S.node_tx[nid] = uint8_t(l.tx); S.node_cfa[nid] = int8_t(l.cfa); S.node_L[nid] = l.Lpos;
        S.node_J[nid] = l.J;
        empty = l.Lpos < 0;
        if (N <= pp.minN || l.J < (N == 8 ? 6.0 : 4.5) * lam || (empty && (N == 8 || l.J < (N <= 32 ? 10.0 : 5.5) * lam)) ||
            (!pp.has(TOOL_C444) && N <= 32 && block_var(E.src + E.at(y, x), E.stride, N) < 0.032 * Q * Q * (N == 32 ? 0.5 : 1.0))) {
            place(l.m);
            return;
        }
    }
    const int h = N >> 1, base = 4 * nid + 1;
    const float* split = E.C + 2 * (O_SPLIT + pp.pid * 4 + lv);
    const bool bt = pp.has(TOOL_BT) && pp.pid == 0 && (N == 16 || N == 32);
    double Js = lam * split[1];
    if (bt) Js += lam * c_bit(E.C, O_BT + pp.pid * 4 + lv, 0);
    const double Jl = l.J + lam * split[0], stop = bt && !empty ? Jl / BT_MIN : Jl;
    for (int q = 0; q < 4; ++q) {
        const int dy = q & 2 ? h : 0, dx = q & 1 ? h : 0;
        search_node(E, base + q, lv + 1, y + dy, x + dx, ly + dy, lx + dx, prev_cbf);
        Js += S.node_J[base + q];
        if (Js > stop) break;  // the other parts cannot change the decision any more
    }
    if (Jl <= Js) place(l.m);
    S.node_split[nid] = Jl <= Js ? 0 : 1;
    S.node_J[nid] = std::min(Jl, Js);
    if (bt && !empty && Jl >= BT_MIN * Js && Jl <= BT_MAX * Js) search_binary(E, nid, lv, y, x, ly, lx, prev_cbf);
}

// ================================================================ Encoder: writing a CTU

struct CtuEmit {
    EncState& st;
    Prob* P;
    const uint8_t* map; int ms;
    const PlaneParams& pp;
    EncScratch& S;
    int prev_cbf;

    void likely(int y, int x, int Hb, int Wb) {
        likely_modes(map + ptrdiff_t(y / MAP_UNIT) * ms + x / MAP_UNIT, ms, y, x, Hb, Wb, S.mpm);
    }

    void rect(int y, int x, int Hb, int Wb, int scan, int si, int m, int L, const int32_t* q) {
        likely(y, x, Hb, Wb);
        e_mode(st, P, pp.pid, m, S.mpm);
        if (pp.has(TOOL_MTS) && Hb <= TXMAX && Wb <= TXMAX) e_tx(st, P, pp.pid, si, m, 0);  // only DCT-II is tried here
        prev_cbf = e_coefs(st, P, q, 64, scan, pp.pid, si, L, prev_cbf, S.A);
    }

    void leaf(int lv, int nid, int y, int x, int N, const int32_t* q) {
        const int m = S.node_m[nid], cfa = S.node_cfa[nid], pid = pp.pid;
        likely(y, x, N, N);
        if (pid > 0) st.bit(P, O_SP + pid * 5 + lv, m == CFL ? 1 : 0);
        if (m == CFL) {
            st.e_sint(P, O_CFA + pid * 17, cfa);
        } else {
            const bool scc = m == IBC_MODE || m == PAL_MODE;
            if (pp.has(TOOL_SCC) && (N == 8 || N == 16)) st.bit(P, O_SCC + pid * 5 + lv, scc ? 1 : 0);
            if (scc) { st.bit(P, O_SCC_T + pid * 5 + lv, m == PAL_MODE ? 1 : 0); prev_cbf = 0; }
            if (m == IBC_MODE) {
                st.e_sint(P, O_IBC_DY + pid * 20, q[0]);
                st.e_sint(P, O_IBC_DX + pid * 20, q[1]);
                return;
            }
            if (m == PAL_MODE) {
                st.bit(P, O_PAL_K + pid * 3, cfa > 2 ? 1 : 0);
                if (cfa > 2) st.bit(P, O_PAL_K + pid * 3 + 1, cfa == 4 ? 1 : 0);
                const auto colour = [&](int j) { return (q[j] >> 4) - 512; };
                st.e_sint(P, O_PAL_V + pid * 34, colour(0));
                for (int j = 1; j < cfa; ++j) st.e_uint(P, O_PAL_V + pid * 34 + 17, colour(j) - colour(j - 1));
                for (int r = 0; r < N; ++r)
                    for (int c = 0; c < N; ++c)
                        palette_bits(pid, cfa, q[r * 64 + c] & 3, c > 0 ? q[r * 64 + c - 1] & 3 : 0, r > 0 ? q[(r - 1) * 64 + c] & 3 : 0,
                                     [&](int i, int b) { st.bit(P, i, b); });
                return;
            }
            e_mode(st, P, pid, m, S.mpm);
        }
        if (pp.has(TOOL_MTS) && N <= TXMAX) e_tx(st, P, pid, lv, m, S.node_tx[nid]);
        prev_cbf = e_coefs(st, P, q, 64, lv, pid, lv, S.node_L[nid], prev_cbf, S.A);
    }

    void node(int nid, int lv, int y, int x) {
        const int N = 64 >> lv, h = N >> 1, split = S.node_split[nid];
        const int32_t* q = &S.qpool[lv][y & 63][x & 63];
        if (N > pp.minN) st.bit(P, O_SPLIT + pp.pid * 4 + lv, split ? 1 : 0);
        if (N <= pp.minN || !split) { leaf(lv, nid, y, x, N, q); return; }
        if (pp.has(TOOL_BT) && pp.pid == 0 && (N == 16 || N == 32)) {
            st.bit(P, O_BT + pp.pid * 4 + lv, split >= 2 ? 1 : 0);
            if (split >= 2) {
                const bool vert = split == 3;
                st.bit(P, O_BTD + pp.pid * 4 + lv, vert ? 1 : 0);
                const int Hb = vert ? N : h, Wb = vert ? h : N, dy = vert ? 0 : h, dx = vert ? h : 0;
                for (int k = 0; k < 2; ++k)
                    rect(y + k * dy, x + k * dx, Hb, Wb, rect_scan(lv, vert), lv + 1, S.bt_m[nid][k], S.bt_L[nid][k], q + k * (dy * 64 + dx));
                return;
            }
        }
        for (int k = 0; k < 4; ++k) node(4 * nid + 1 + k, lv + 1, y + (k & 2 ? h : 0), x + (k & 1 ? h : 0));
    }
};

// ================================================================ Encoder: planes

// Codes one padded plane and leaves its unfiltered reconstruction in rec. Returns one stream per band.
std::vector<std::vector<uint8_t>> encode_plane(const Plane& src, const Plane* lds, const PlaneParams& pp,
                                               const int8_t* dqp, int max_threads, Plane& rec) {
    const int H = src.H, W = src.W, n_rows = H / 64, n_cols = W / 64, nb = band_count(n_rows, pp.tools), ms = W / MAP_UNIT;
    const bool wpp = pp.has(TOOL_WPP);
    rec.init(H, W);
    std::vector<uint8_t> map(size_t(H / MAP_UNIT) * ms, 0);
    std::vector<std::vector<uint8_t>> out(nb);
    std::vector<std::vector<Prob>> sync(wpp ? nb : 0);
    std::vector<std::atomic<int>> done(nb);
    const std::vector<Prob> fresh = initial_contexts(pp.Q);
    const int nw = worker_count(max_threads, nb);
    std::vector<std::unique_ptr<EncScratch>> scratch(nw);
    for (auto& s : scratch) s = std::make_unique<EncScratch>();

    JobGraph g;
    for (int k = 0; k < nb; ++k) g.add(k, [&, k](int w) {
        EncScratch& S = *scratch[w];
        EncState st(8192);
        std::vector<Prob> P = fresh;
        int prev_cbf = 0;
        // With WPP rows see the whole plane, otherwise a band is coded like a plane of its own
        const int ry0 = wpp ? k : k * BAND_ROWS, ry1 = wpp ? k + 1 : std::min(n_rows, ry0 + BAND_ROWS);
        const int top = wpp ? 0 : ry0 * 64, h = wpp ? H : (ry1 - ry0) * 64;
        uint8_t* bmap = map.data() + size_t(top / MAP_UNIT) * ms;
        for (int ry = ry0; ry < ry1; ++ry) {
            for (int cx = 0; cx < n_cols; ++cx) {
                if (wpp && k > 0) {
                    g.wait(done[k - 1], std::min(cx + 2, n_cols));
                    if (cx == 0) P = sync[k - 1];
                }
                bit_costs(P.data(), S.costs.data());
                rank_costs(S.costs.data(), pp.pid, S.rk);
                const CtuEnc E{pp, S, S.costs.data(), src.at(top, 0), rec.at(top, 0), lds ? lds->at(top, 0) : nullptr, src.stride,
                               bmap, ms, h, W, top, dqp ? aq_dqp_scale(dqp[size_t(ry) * n_cols + cx]) : 1.0};
                const int y = ry * 64 - top, x = cx * 64;
                search_node(E, 0, 0, y, x, 0, 0, prev_cbf);
                CtuEmit out_ctu{st, P.data(), bmap, ms, pp, S, prev_cbf};
                out_ctu.node(0, 0, y, x);
                prev_cbf = out_ctu.prev_cbf;
                if (wpp) {
                    if (cx == std::min(1, n_cols - 1)) {
                        sync[k] = P;
                        if (k + 1 < nb) g.release(k + 1);
                    }
                    done[k].store(cx + 1, std::memory_order_release);
                }
            }
        }
        st.finish();
        out[k] = std::move(st.out);
    });
    if (wpp) for (int k = 1; k < nb; ++k) g.hold(k);
    g.run(nw);
    return out;
}

inline double block_ssd(const float* a, int as, const float* b, int bs, int N) {
    double s = 0.0;
    for (int r = 0; r < N; ++r) {
        F8 v{};
        for (int c = 0; c < N; c += 8) { const F8 d = load<F8>(a + ptrdiff_t(r) * as + c) - load<F8>(b + ptrdiff_t(r) * bs + c); v += d * d; }
        s += hsum(v);
    }
    return s;
}

// Deringing where it pays: filters rec and returns the flags per 32x32 block.
std::vector<uint8_t> fit_cdef(Plane& rec, const Plane& src, const PlaneParams& pp, int threads) {
    const int nw = rec.W / 32;
    std::vector<uint8_t> flags(size_t(rec.H / 32) * nw, 0);
    rec.pad();
    const Plane in = rec;
    const float str = cdef_strength(float(pp.Q));
    parallel_for(threads, rec.H / 32, [&](int, int by) {
        alignas(32) float out[32 * 32];
        for (int bx = 0; bx < nw; ++bx) {
            const float *p = in.at(by * 32, bx * 32), *o = src.at(by * 32, bx * 32);
            for (int k = 0; k < 16; ++k)
                cdef_block8(p + ptrdiff_t(k / 4 * 8) * in.stride + k % 4 * 8, in.stride, str, out + k / 4 * 8 * 32 + k % 4 * 8, 32);
            if (block_ssd(o, src.stride, out, 32, 32) + pp.lam >= block_ssd(o, src.stride, p, in.stride, 32)) continue;
            flags[size_t(by) * nw + bx] = 1;
            copy_block(out, 32, rec.at(by * 32, bx * 32), rec.stride, 32, 32);
        }
    });
    return flags;
}

// Wiener filters for the classes of a plane, by least squares: fills p and filters rec where it pays.
void fit_alf(Plane& rec, const Plane& src, const PlaneParams& pp, SideInfo::Plane& p, int threads) {
    const auto& T = tbl();
    const auto &dys = pp.pid ? T.ALF_DY2 : T.ALF_DY3, &dxs = pp.pid ? T.ALF_DX2 : T.ALF_DX3;
    const int nf = int(dys.size()), nh = rec.H / 64, nw = rec.W / 64;
    const size_t npix = size_t(rec.H) * rec.W;
    const int step = npix >= 1048576 ? 4 : npix >= 262144 ? 2 : 1;
    const int64_t min_cnt = step == 4 ? 20 : step > 1 ? 50 : 200;
    rec.pad();
    const Plane in = rec;
    std::vector<uint8_t> cls(size_t(nh) * nw * ALF_CELLS * ALF_CELLS);

    struct Gram {
        double XTX[ALF_CLASSES][12][12]{}, XTy[ALF_CLASSES][12]{};
        int64_t cnt[ALF_CLASSES]{};
    };
    std::vector<Gram> acc(nh);
    parallel_for(threads, nh, [&](int, int by) {
        Gram& G = acc[by];
        for (int bx = 0; bx < nw; ++bx) {
            uint8_t* cc = &cls[(size_t(by) * nw + bx) * ALF_CELLS * ALF_CELLS];
            const float *s = in.at(by * 64, bx * 64), *o = src.at(by * 64, bx * 64);
            alf_classes(s, in.stride, cc);
            for (int r = 0; r < 64; r += step)
                for (int c = 0; c < 64; c += step) {
                    const int k = cc[r / 4 * ALF_CELLS + c / 4];
                    const float* q = s + ptrdiff_t(r) * in.stride + c;
                    double f[12];
                    for (int j = 0; j < nf; ++j) {
                        const ptrdiff_t off = ptrdiff_t(dys[j]) * in.stride + dxs[j];
                        f[j] = (q[off] + q[-off]) - 2.0f * q[0];
                    }
                    const double e = o[ptrdiff_t(r) * src.stride + c] - q[0];
                    ++G.cnt[k];
                    for (int j = 0; j < nf; ++j) {
                        G.XTy[k][j] += f[j] * e;
                        for (int i = j; i < nf; ++i) G.XTX[k][j][i] += f[j] * f[i];
                    }
                }
        }
    });
    for (int t = 1; t < nh; ++t)
        for (int c = 0; c < ALF_CLASSES; ++c) {
            acc[0].cnt[c] += acc[t].cnt[c];
            for (int j = 0; j < nf; ++j) {
                acc[0].XTy[c][j] += acc[t].XTy[c][j];
                for (int i = j; i < nf; ++i) acc[0].XTX[c][j][i] += acc[t].XTX[c][j][i];
            }
        }
    Gram& G = acc[0];
    p.alf_wq.assign(size_t(ALF_CLASSES) * nf, 0);
    p.alf.assign(size_t(nh) * nw, 0);
    bool any_use = false;
    for (int c = 0; c < ALF_CLASSES; ++c) {
        p.alf_use[c] = 0;
        if (G.cnt[c] <= min_cnt) continue;
        double A[12][12], w[12];
        for (int j = 0; j < nf; ++j)
            for (int i = 0; i < nf; ++i) {
                if (i < j) G.XTX[c][j][i] = G.XTX[c][i][j];
                A[j][i] = G.XTX[c][j][i] + (j == i ? 1e-3 : 0.0);
            }
        if (!solve_linear_sys(nf, A, G.XTy[c], w)) continue;
        int bits = 0;
        double gain = 0.0;
        int32_t* wq = &p.alf_wq[size_t(c) * nf];
        for (int j = 0; j < nf; ++j) {
            wq[j] = int32_t(std::llround(std::max(-63.0, std::min(63.0, w[j] * 64.0))));
            w[j] = wq[j] / 64.0;
            bits += 2 + 2 * bit_len(std::abs(wq[j]));
        }
        for (int j = 0; j < nf; ++j) {
            double ax = 0.0;
            for (int i = 0; i < nf; ++i) ax += G.XTX[c][j][i] * w[i];
            gain += w[j] * (2.0 * G.XTy[c][j] - ax);
        }
        if (gain * (step * step) > pp.lam * bits) { p.alf_use[c] = 1; any_use = true; }
        else std::fill_n(wq, nf, 0);
    }
    if (!any_use) return;
    const AlfFilter filter(pp.pid, p.alf_use, p.alf_wq.data());
    parallel_for(threads, nh, [&](int, int by) {
        alignas(32) float out[64 * 64];
        for (int bx = 0; bx < nw; ++bx) {
            const float *s = in.at(by * 64, bx * 64), *o = src.at(by * 64, bx * 64);
            filter.apply(s, in.stride, &cls[(size_t(by) * nw + bx) * ALF_CELLS * ALF_CELLS], out, 64);
            if (block_ssd(o, src.stride, out, 64, 64) + pp.lam >= block_ssd(o, src.stride, s, in.stride, 64)) continue;
            p.alf[size_t(by) * nw + bx] = 1;
            copy_block(out, 64, rec.at(by * 64, bx * 64), rec.stride, 64, 64);
        }
    });
}

// Second check for images with many equal neighbours. Photos with clipped or cut-out backgrounds have them
// too, but their detailed 16x16 blocks hold hundreds of colours; text and graphics blocks hold few.
bool detail_is_photo(const uint8_t* img, int H, int W) {
    size_t active = 0, few = 0;
    for (int by = 0; by + 16 <= H; by += 16) {
        for (int bx = 0; bx + 16 <= W; bx += 16) {
            int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
            uint32_t k[256];
            for (int r = 0; r < 16; ++r) {
                const uint8_t* p = img + (size_t(by + r) * W + bx) * 3;
                for (int c = 0; c < 16; ++c, p += 3) {
                    for (int j = 0; j < 3; ++j) { lo[j] = std::min(lo[j], int(p[j])); hi[j] = std::max(hi[j], int(p[j])); }
                    k[r * 16 + c] = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[2];
                }
            }
            if (std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}) < 24) continue;
            ++active;
            std::sort(k, k + 256);
            if (std::unique(k, k + 256) - k <= 64) ++few;
        }
    }
    return active > 0 && double(few) < 0.15 * double(active);
}

bool is_screen_img(const uint8_t* img, int H, int W) {
    if (W <= 2 || H < 1) return false;
    size_t hits_h = 0, tot_h = 0;
    for (int y = 0; y < H; y += 2) {
        const uint8_t* row = img + size_t(y) * W * 3;
        for (int x = 0; x + 2 < W; x += 2) {
            const uint8_t* a = row + size_t(x) * 3;
            const uint8_t* b = row + size_t(x + 2) * 3;
            if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) ++hits_h;
            ++tot_h;
        }
    }
    if (tot_h > 0 && double(hits_h) / double(tot_h) > 0.35) return !detail_is_photo(img, H, W);
    size_t hits_v = 0, tot_v = 0;
    for (int y = 0; y + 2 < H; y += 2) {
        const uint8_t* r0 = img + size_t(y) * W * 3;
        const uint8_t* r1 = img + size_t(y + 2) * W * 3;
        for (int x = 0; x < W; x += 2) {
            if (r0[x * 3] == r1[x * 3] && r0[x * 3 + 1] == r1[x * 3 + 1] && r0[x * 3 + 2] == r1[x * 3 + 2]) ++hits_v;
            ++tot_v;
        }
    }
    return tot_v > 0 && double(hits_v) / double(tot_v) > 0.35 && !detail_is_photo(img, H, W);
}

// ================================================================ Header

inline void write_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(uint8_t(v)); out.push_back(uint8_t(v >> 8));
}
inline void write_f32_le(std::vector<uint8_t>& out, float v) {
    const uint32_t u = std::bit_cast<uint32_t>(v);
    for (int k = 0; k < 32; k += 8) out.push_back(uint8_t(u >> k));
}
inline uint16_t read_u16_le(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline float read_f32_le(const uint8_t* p) {
    return std::bit_cast<float>(uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24));
}

struct Header {
    int W = 0, H = 0;
    float Q = 0.0f;
    uint16_t tools = 0;
    int min_luma = 4, min_chroma = 4;  // smallest block sizes
    int qm = 0, qm_c = 0;              // quantizer matrix slope for luma and chroma, 1/16
    int chroma_q = 45;                 // chroma step relative to Q, 1/64
};

void write_varint(std::vector<uint8_t>& out, size_t v) {
    for (; v >= 128; v >>= 7) out.push_back(uint8_t(v | 128));
    out.push_back(uint8_t(v));
}

void write_header(std::vector<uint8_t>& out, const Header& h) {
    out.insert(out.end(), MAGIC_V6, MAGIC_V6 + 4);
    write_u16_le(out, uint16_t(h.W));
    write_u16_le(out, uint16_t(h.H));
    write_f32_le(out, h.Q);
    write_u16_le(out, h.tools);
    if (h.tools & TOOL_LOSSLESS) return;
    out.push_back(uint8_t((bit_len(h.min_luma) - 1) | ((bit_len(h.min_chroma) - 1) << 4)));
    out.push_back(uint8_t(h.qm));
    out.push_back(uint8_t(h.qm_c));
    out.push_back(uint8_t(h.chroma_q));
}

struct Reader {
    const uint8_t* p;
    size_t left;

    const uint8_t* take(size_t n) {
        if (n > left) throw std::invalid_argument("Truncated V6 stream");
        const uint8_t* q = p;
        p += n; left -= n;
        return q;
    }
    size_t varint() {
        size_t v = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            const uint8_t b = *take(1);
            v |= size_t(b & 127) << shift;
            if (b < 128) return v;
        }
        throw std::invalid_argument("Invalid V6 length");
    }
};

Header read_header(Reader& in) {
    if (in.left < 14 || std::memcmp(in.p, MAGIC_V6, 4) != 0) throw std::invalid_argument("Not a V6 stream");
    const uint8_t* b = in.take(14);
    Header h;
    h.W = read_u16_le(b + 4); h.H = read_u16_le(b + 6);
    h.Q = read_f32_le(b + 8);
    h.tools = read_u16_le(b + 12);
    if (h.W < 1 || h.H < 1 || uint64_t(h.W) * h.H > MAX_PIXELS_V6 || !(h.Q > 0.0f && h.Q <= 1000.0f))
        throw std::invalid_argument("Invalid V6 header");
    if (h.tools & ~ALL_TOOLS) throw std::invalid_argument("This V6 stream uses coding tools of a newer version");
    if (h.tools & ~BUILD_TOOLS) throw std::invalid_argument("This build leaves out coding tools that this V6 stream needs");
    if (h.tools & TOOL_LOSSLESS) return h;
    b = in.take(4);
    const int l = b[0] & 15, c = b[0] >> 4;
    if (l < 2 || l > 6 || c < 2 || c > 6 || b[3] == 0 || ((h.tools & TOOL_SCC) && !(h.tools & TOOL_C444)))
        throw std::invalid_argument("Invalid V6 header");
    h.min_luma = 1 << l; h.min_chroma = 1 << c;
    h.qm = b[1]; h.qm_c = b[2]; h.chroma_q = b[3];
    return h;
}

inline int pad_to_ctu(int v) { return (v + 63) / 64 * 64; }

// Quantizer steps of a plane: they grow with the frequency by the slope of the quantizer matrix.
PlaneParams make_plane_params(const Header& h, int pid) {
    PlaneParams pp;
    pp.pid = pid;
    pp.minN = pid ? h.min_chroma : h.min_luma;
    pp.tools = h.tools;
    pp.Q = pid ? double(h.Q) * h.chroma_q / 64.0 : double(h.Q);
    const double slope = (pid ? h.qm_c : h.qm) / 16.0;
    for (int si = 0; si < 11; ++si) {
        const int Hb = si < 5 ? SIZES[si] : RECT_H[si - 5], Wb = si < 5 ? SIZES[si] : RECT_W[si - 5];
        pp.step[si].resize(size_t(Hb) * Wb);
        for (int r = 0; r < Hb; ++r)
            for (int c = 0; c < Wb; ++c) {
                const double fy = double(r) / Hb, fx = double(c) / Wb;
                pp.step[si][size_t(r) * Wb + c] = float(pp.Q * (1.0 + slope * std::sqrt(0.5 * (fy * fy + fx * fx))));
            }
    }
    return pp;
}

void add_encoder_params(PlaneParams& pp, bool quick, bool realtime, bool psnr) {
    if (quick) pp.limit2 = pp.limit3 = 1.1f;
    pp.ntx = realtime ? 1 : 3;
    pp.lam = (psnr ? LAMBDA_K_PSNR : LAMBDA_K) * pp.Q * pp.Q;
    const auto& Tab = tbl();
    pp.qp.Q = float(pp.Q); pp.qp.lam = float(pp.lam);
    for (int i = 1; i < 512; ++i) pp.qp.lam_dR[i] = float(pp.lam) * (Tab.LVL_LUT[i] - Tab.LVL_LUT[i - 1]);
    for (int k = 1; k <= 4096; ++k) pp.qp.log2_tab[k] = float(fixed_log2(double(k)));
    for (int si = 0; si < 11; ++si) {
        pp.qn[si].resize(pp.step[si].size());
        for (size_t k = 0; k < pp.qn[si].size(); ++k) pp.qn[si][k] = float(pp.Q / double(pp.step[si][k]));
    }
}

// ================================================================ Colour output and chroma from luma

// Gives access to a row of a plane, whole or rolling.
template <class A, class B, class C>
void output_rows(A Y, B Cb, C Cr, int ch, int cw, int W, bool c444, int y0, int y1, uint8_t* rgb) {
    std::vector<float> tmp(size_t(3) * W + 32);
    float *t = tmp.data(), *u = t + cw + 8, *v = u + W;
    for (int y = y0; y < y1; ++y) {
        uint8_t* out = rgb + size_t(y) * W * 3;
        if (c444) { ycc2rgb_row(Y(y), Cb(y), Cr(y), out, W); continue; }
        const int a = std::max(0, y - 1) / 2, b = y == 0 ? 0 : std::min(a + 1, ch - 1);
        const int near = y & 1 ? a : b, far = y & 1 ? b : a;
        up2_row(Cb(near), Cb(far), t, u, cw, W);
        up2_row(Cr(near), Cr(far), t, v, cw, W);
        ycc2rgb_row(Y(y), u, v, out, W);
    }
}

// CfL luma for chroma row y: the mean of 2x2 luma pixels, or a copy for 4:4:4. Wc is the chroma width.
template <class A>
void luma_for_chroma(A Y, int yH, int yW, int Wc, bool c444, int y, float* out) {
    if (c444) { std::memcpy(out, Y(y), size_t(Wc) * sizeof(float)); return; }
    const int r = std::min(y, yH / 2 - 1), n = std::min(Wc, yW / 2);
    const float *p = Y(2 * r), *q = Y(2 * r + 1);
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        const F8 s = load<F8>(p + 2 * x) + load<F8>(q + 2 * x);
        store(out + x, (__builtin_shufflevector(s, s, 0, 2, 4, 6) + __builtin_shufflevector(s, s, 1, 3, 5, 7)) * 0.25f);
    }
    std::fill(out + n, out + Wc, out[n - 1]);
}

// ================================================================ Decoder

struct DecScratch {
    alignas(32) float pred[4096]{}, res[4096]{}, tmp[4096]{};
    alignas(32) float coef[4096]{};      // all zero between blocks
    uint16_t A[66 * CTX_STRIDE]{};       // contexts of the coefficient coder, all zero between blocks
    Refs refs;
};

// Decodes the blocks of one CTU. y counts from the top of the band, rec and map point to the CTU.
struct CtuDec {
    DecState& ds;
    Prob* P;
    DecScratch& S;
    const PlaneParams& pp;
    float* rec; const float* lds; int stride;
    uint8_t* map; int ms;
    int y0, x0, W;
    float q_scale;
    int prev_cbf;

    // One block: predicted from its neighbours, or from luma with m == CFL
    void block(int y, int x, int Hb, int Wb, int scan, int si, int m, int cfa, bool mts) {
        const int tx = mts && Hb <= TXMAX && Wb <= TXMAX ? d_tx(ds, P, pp.pid, si, m) : 0;
        int nr = 0, nc = 0;
        const bool cbf = d_coefs(ds, P, S.coef, pp.step[scan].data(), q_scale, scan, pp.pid, si, prev_cbf, S.A, nr, nc);
        prev_cbf = cbf ? 1 : 0;
        if (cbf) {
            inv_tx(S.coef, nr, nc, S.res, S.tmp, Hb, Wb, tx);
            for (int r = 0; r < nr; ++r) std::memset(S.coef + r * Wb, 0, size_t(nc) * sizeof(float));
        }
        const ptrdiff_t at = ptrdiff_t(y - y0) * stride + (x - x0);
        uint8_t* mp = map + (y - y0) / MAP_UNIT * ms + (x - x0) / MAP_UNIT;
        Refs& R = S.refs;
        R.fine = pp.has(TOOL_FINE);
        fill_refs(R, rec + at, stride, mp, ms, y, x, Hb, Wb, W);
        if (m == CFL) {
            const float *l = lds + at, mean = cfl_mean(l, stride, y, x, Hb), alpha = float(cfa) * 0.0625f;
            for (int r = 0; r < Hb; ++r)
                for (int c = 0; c < Wb; ++c) S.pred[r * Wb + c] = R.dc + alpha * (l[ptrdiff_t(r) * stride + c] - mean);
        } else {
            if (m >= 3) {
                const bool s = smooth_refs(m, si);
                if (s) R.smooth();
                if (m < 19) R.reverse(s);
            }
            predict(R, m, si, Hb, Wb, S.pred);
        }
        for (int r = 0; r < Hb; ++r) {
            float* o = rec + at + ptrdiff_t(r) * stride;
            const float *p = S.pred + r * Wb, *d = S.res + r * Wb;
            if (!cbf) std::memcpy(o, p, size_t(Wb) * sizeof(float));
            else if (Wb == 4) store(o, load<F4>(p) + load<F4>(d));
            else for (int c = 0; c < Wb; c += 8) store(o + c, load<F8>(p + c) + load<F8>(d + c));
        }
        set_map(mp, ms, Hb, Wb, m);
    }

    void rect(int y, int x, int Hb, int Wb, int scan, int si) {
        int mpm[3];
        likely_modes(map + (y - y0) / MAP_UNIT * ms + (x - x0) / MAP_UNIT, ms, y, x, Hb, Wb, mpm);
        block(y, x, Hb, Wb, scan, si, d_mode(ds, P, pp.pid, mpm), 0, pp.has(TOOL_MTS));
    }

    void screen_block(int lv, int y, int x, int N) {
        const int pid = pp.pid;
        float* o = rec + ptrdiff_t(y - y0) * stride + (x - x0);
        prev_cbf = 0;
        set_map(map + (y - y0) / MAP_UNIT * ms + (x - x0) / MAP_UNIT, ms, N, N, 0);
        if (!ds.bit(P, O_SCC_T + pid * 5 + lv)) {
            const int dy = ds.d_sint(P, O_IBC_DY + pid * 20), dx = ds.d_sint(P, O_IBC_DX + pid * 20);
            // Farther rows may already be gone, and further to the right the row above may still be in work
            const bool valid = dy >= -IBC_REACH && dy <= 0 && y + dy >= 0 && dx >= -x && dx <= std::min(W, x0 + 128) - N - x;
            for (int r = 0; r < N; ++r)
                for (int c = 0; c < N; ++c) o[ptrdiff_t(r) * stride + c] = valid ? o[ptrdiff_t(r + dy) * stride + c + dx] : 0.0f;
            return;
        }
        int uk = 2, pal[4]{}, idx[16][16];
        if (ds.bit(P, O_PAL_K + pid * 3)) uk = ds.bit(P, O_PAL_K + pid * 3 + 1) ? 4 : 3;
        pal[0] = std::clamp(ds.d_sint(P, O_PAL_V + pid * 34), -255, 255);
        for (int j = 1; j < uk; ++j) pal[j] = std::clamp(pal[j - 1] + ds.d_uint(P, O_PAL_V + pid * 34 + 17), -255, 255);
        const int eq = O_PAL_EQ + pid * 4, ix = O_PAL_IDX + pid * 4;
        for (int r = 0; r < N; ++r)
            for (int c = 0; c < N; ++c) {
                const int li = c > 0 ? idx[r][c - 1] : 0, ti = r > 0 ? idx[r - 1][c] : 0;
                int v;
                if (ds.bit(P, eq)) v = li != ti && ds.bit(P, eq + 1) ? ti : li;
                else if (uk == 2) v = 1 - li;
                else if (uk == 3) v = ds.bit(P, ix) ? 1 + ds.bit(P, ix + 1) : 0;
                else { v = ds.bit(P, ix) << 1; v |= ds.bit(P, ix + 1); }
                idx[r][c] = v;
                o[ptrdiff_t(r) * stride + c] = float(pal[v]);
            }
    }

    void leaf(int lv, int y, int x, int N) {
        const int pid = pp.pid;
        if (pid > 0 && ds.bit(P, O_SP + pid * 5 + lv)) {
            const int cfa = ds.d_sint(P, O_CFA + pid * 17);
            block(y, x, N, N, lv, lv, CFL, cfa, pp.has(TOOL_MTS));
            return;
        }
        if (pp.has(TOOL_SCC) && (N == 8 || N == 16) && ds.bit(P, O_SCC + pid * 5 + lv)) { screen_block(lv, y, x, N); return; }
        rect(y, x, N, N, lv, lv);
    }

    void node(int lv, int y, int x) {
        const int N = 64 >> lv, h = N >> 1, pid = pp.pid;
        if (N <= pp.minN || !ds.bit(P, O_SPLIT + pid * 4 + lv)) { leaf(lv, y, x, N); return; }
        if (pp.has(TOOL_BT) && pid == 0 && (N == 16 || N == 32) && ds.bit(P, O_BT + pid * 4 + lv)) {
            const bool vert = ds.bit(P, O_BTD + pid * 4 + lv) != 0;
            const int Hb = vert ? N : h, Wb = vert ? h : N, scan = rect_scan(lv, vert);
            rect(y, x, Hb, Wb, scan, lv + 1);
            rect(vert ? y : y + h, vert ? x + h : x, Hb, Wb, scan, lv + 1);
            return;
        }
        for (int k = 0; k < 4; ++k) node(lv + 1, y + (k & 2 ? h : 0), x + (k & 1 ? h : 0));
    }
};

struct BandRef { const uint8_t* ptr; size_t len; };

// One plane of the decoder: its CTU rows are decoded into the first ring, every filter writes the next one.
struct PlaneDec {
    int H = 0, W = 0, rows = 0, cols = 0, ms = 0;
    PlaneParams pp;
    std::vector<BandRef> bands;
    const int8_t* dqp = nullptr;
    const SideInfo::Plane* side = nullptr;

    struct Band { DecState ds; std::vector<Prob> P; int prev_cbf = 0; };
    std::vector<Prob> fresh;
    std::vector<Band> state;                   // per band
    std::vector<std::vector<Prob>> sync;       // contexts for the next row (WPP)
    std::vector<std::atomic<int>> done;        // decoded CTUs per row
    std::vector<uint8_t> map;                  // one line, then 16 lines per slot
    std::vector<Ring> rings;
    std::vector<Tool> filters;                 // filters[i] reads rings[i] and writes rings[i + 1]
    std::vector<std::vector<int>> jobs;        // [step][row]; step 0 decodes, step i + 1 is filters[i]
    std::unique_ptr<AlfFilter> alf;

    Ring& result() { return rings.back(); }
    bool wpp() const { return pp.has(TOOL_WPP); }

    void setup(int threads, int extra_slots) {
        rows = H / 64; cols = W / 64; ms = W / MAP_UNIT;
        fresh = initial_contexts(pp.Q);
        state.resize(bands.size());
        sync.resize(wpp() ? size_t(rows) : 0);
        done = std::vector<std::atomic<int>>(size_t(rows));
        const auto used = [](const std::vector<uint8_t>& f) { return std::any_of(f.begin(), f.end(), [](uint8_t v) { return v != 0; }); };
        if (pp.has(TOOL_CDEF) && used(side->cdef)) filters.push_back(TOOL_CDEF);
        if (pp.has(TOOL_ALF) && used(side->alf)) {
            filters.push_back(TOOL_ALF);
            alf = std::make_unique<AlfFilter>(pp.pid, side->alf_use, side->alf_wq.data());
        }
        rings.resize(filters.size() + 1);
        for (size_t i = 0; i < rings.size(); ++i) {
            int slots = 4 + (i == 0 ? threads * (wpp() ? 1 : BAND_ROWS) : threads);
            if (i + 1 == rings.size()) slots += extra_slots;
            rings[i].init(rows, W, slots, i == 0 && pp.has(TOOL_SCC) ? IBC_REACH : FILTER_PAD);
        }
        map.resize(size_t(rings[0].slots * (64 / MAP_UNIT) + 1) * ms);
    }

    void decode_row(JobGraph& g, int k, int next_job, DecScratch& S, Ring* lds) {
        const int b = wpp() ? k : k / BAND_ROWS, top = wpp() ? 0 : b * BAND_ROWS * 64;
        Band& B = state[size_t(b)];
        if (wpp() || k % BAND_ROWS == 0) {
            B.ds.init(bands[size_t(b)].ptr, bands[size_t(b)].len);
            B.P = wpp() && k > 0 ? std::move(sync[size_t(k) - 1]) : fresh;
        }
        Ring& R = rings[0];
        const int slot = k % R.slots, units = 64 / MAP_UNIT;
        uint8_t* mrow = map.data() + size_t(slot * units + 1) * ms;
        std::memset(mrow, 0, size_t(units) * ms);
        // Damaged data can copy from pixels that are not decoded yet: these read as 0
        if (pp.has(TOOL_SCC)) std::fill_n(R.row(k) - SIDE_PAD, size_t(64) * size_t(R.stride), 0.0f);
        for (int cx = 0; cx < cols; ++cx) {
            if (wpp() && k > 0) g.wait(done[size_t(k) - 1], std::min(cx + 2, cols));
            const int x = cx * 64;
            CtuDec c{B.ds, B.P.data(), S, pp, R.row(k) + x, lds ? lds->row(k) + x : nullptr, R.stride, mrow + x / MAP_UNIT, ms,
                     k * 64 - top, x, W, dqp ? float(aq_dqp_scale(dqp[size_t(k) * cols + cx])) : 1.0f, B.prev_cbf};
            c.node(0, k * 64 - top, x);
            B.prev_cbf = c.prev_cbf;
            R.mirror_bottom(k, x, 64);
            if (slot == R.slots - 1) std::memcpy(map.data() + x / MAP_UNIT, mrow + (units - 1) * ms + x / MAP_UNIT, size_t(units));
            if (wpp() && cx == std::min(1, cols - 1) && k + 1 < rows) {
                sync[size_t(k)] = B.P;
                g.release(next_job);
            }
            done[size_t(k)].store(cx + 1, std::memory_order_release);
        }
        R.finish(k);
    }

    void filter_row(size_t f, int k) {
        Ring &in = rings[f], &out = rings[f + 1];
        const int st = in.stride;
        const float str = cdef_strength(float(pp.Q));
        for (int cx = 0; cx < cols; ++cx) {
            const float* s = in.row(k) + cx * 64;
            float* d = out.row(k) + cx * 64;
            if (filters[f] == TOOL_ALF) {
                if (side->alf[size_t(k) * cols + cx]) {
                    uint8_t cls[ALF_CELLS * ALF_CELLS];
                    alf_classes(s, st, cls);
                    alf->apply(s, st, cls, d, st);
                } else {
                    copy_block(s, st, d, st, 64, 64);
                }
                continue;
            }
            for (int q = 0; q < 4; ++q) {
                const ptrdiff_t at = ptrdiff_t(q / 2 * 32) * st + q % 2 * 32;
                if (!side->cdef[size_t(k * 2 + q / 2) * (cols * 2) + cx * 2 + q % 2]) { copy_block(s + at, st, d + at, st, 32, 32); continue; }
                for (int i = 0; i < 16; ++i) {
                    const ptrdiff_t e = at + ptrdiff_t(i / 4 * 8) * st + i % 4 * 8;
                    cdef_block8(s + e, st, str, d + e, st);
                }
            }
        }
        out.mirror_bottom(k, 0, W);
        out.finish(k);
    }

    // Adds the jobs of this plane. row_time gives the order of a row among all planes.
    template <class T>
    void add_jobs(JobGraph& g, std::vector<std::unique_ptr<DecScratch>>& scratch, Ring* lds, T row_time) {
        jobs.assign(filters.size() + 1, std::vector<int>(size_t(rows)));
        for (size_t s = 0; s < jobs.size(); ++s)
            for (int k = 0; k < rows; ++k) {
                const int prio = (row_time(k) + int(s)) * 16 + pp.pid * 4 + int(s);
                if (s > 0) { jobs[s][size_t(k)] = g.add(prio, [this, s, k](int) { filter_row(s - 1, k); }); continue; }
                jobs[0][size_t(k)] = g.add(prio, [this, &g, &scratch, lds, k](int w) {
                    decode_row(g, k, k + 1 < rows ? jobs[0][size_t(k) + 1] : -1, *scratch[size_t(w)], lds);
                });
            }
        for (int k = 1; k < rows; ++k) {
            if (wpp()) g.hold(jobs[0][size_t(k)]);
            else if (k % BAND_ROWS != 0) g.after(jobs[0][size_t(k)], jobs[0][size_t(k) - 1]);
        }
        for (size_t s = 1; s < jobs.size(); ++s)
            for (int k = 0; k < rows; ++k)
                for (int i = std::max(0, k - 1); i <= std::min(rows - 1, k + 1); ++i) g.after(jobs[s][size_t(k)], jobs[s - 1][size_t(i)]);
        for (size_t s = 0; s < jobs.size(); ++s) {
            std::vector<std::vector<int>> readers(size_t(rows) + 1);  // of row j - 1; row -1 is the border above
            for (int j = -1; j < rows; ++j) {
                auto& r = readers[size_t(j) + 1];
                if (s == 0 && j + 1 < rows) r.push_back(jobs[0][size_t(j) + 1]);
                if (s + 1 < jobs.size())
                    for (int i = std::max(0, j - 1); i <= std::min(rows - 1, j + 1); ++i) r.push_back(jobs[s + 1][size_t(i)]);
            }
            reuse(g, rings[s], jobs[s], readers);
        }
    }

    // Lets the writers of a ring wait until nobody needs the rows that they replace.
    static void reuse(JobGraph& g, const Ring& R, const std::vector<int>& writers, const std::vector<std::vector<int>>& readers) {
        if (R.slots == R.n) return;  // no slot is used twice
        for (int j = -1; j + R.slots <= R.n; ++j) {
            const int w = writers[size_t(std::min(j + R.slots, R.n - 1))];  // the last row also writes the border below
            for (int r : readers[size_t(j) + 1]) if (r != w) g.after(w, r);
        }
    }
};

// Luma, chroma and RGB rows advance together, so memory grows with the width only.
void decode_planes(PlaneDec (&pl)[3], int H, int W, bool c444, int threads, uint8_t* rgb) {
    const int ch = c444 ? H : (H + 1) / 2, cw = c444 ? W : (W + 1) / 2, sub = c444 ? 1 : 2;
    PlaneDec& Y = pl[0];
    const int nw = worker_count(threads, 16);
    std::vector<std::unique_ptr<DecScratch>> scratch(nw);
    for (auto& s : scratch) s = std::make_unique<DecScratch>();
    for (PlaneDec& p : pl) p.setup(nw, &p == &Y ? 8 : 4);
    const int n = pl[1].rows;
    Ring lds;
    lds.init(n, pl[1].W, nw * (Y.wpp() ? 1 : BAND_ROWS) + 4, FILTER_PAD);

    JobGraph g;
    Y.add_jobs(g, scratch, nullptr, [](int k) { return k; });
    const int lag = sub - 1 + int(Y.filters.size());
    const auto chroma_time = [&](int k) { return k * sub + lag; };
    for (int p : {1, 2}) pl[p].add_jobs(g, scratch, &lds, chroma_time);
    std::vector<int> down(n), out(n);
    const auto last = [](PlaneDec& p) -> std::vector<int>& { return p.jobs.back(); };
    for (int j = 0; j < n; ++j) {
        down[j] = g.add(chroma_time(j) * 16 + 3, [&, j](int) {
            for (int y = j * 64; y < j * 64 + 64; ++y)
                luma_for_chroma([&](int r) { return Y.result().line(r); }, Y.H, Y.W, lds.W, c444, y, lds.line(y));
            lds.mirror_bottom(j, 0, lds.W);
        });
        out[j] = g.add((chroma_time(j) + 2) * 16 + 15, [&, j](int) {
            const int y0 = c444 ? j * 64 : std::max(0, j * 128 - 1), y1 = j == n - 1 ? H : c444 ? j * 64 + 64 : j * 128 + 127;
            output_rows([&](int r) { return Y.result().line(r); }, [&](int r) { return pl[1].result().line(r); },
                        [&](int r) { return pl[2].result().line(r); }, ch, cw, W, c444, y0, std::min(H, y1), rgb);
        });
    }
    // Luma rows that a chroma row needs, and who needs the finished rows
    std::vector<std::vector<int>> ry(size_t(Y.rows) + 1), rc(size_t(n) + 1), rl(size_t(n) + 1);
    for (int j = 0; j < n; ++j) {
        for (int k = std::max(0, j * sub - (sub - 1)); k <= std::min(Y.rows - 1, j * sub + sub - 1); ++k) {
            g.after(out[j], last(Y)[size_t(k)]);
            ry[size_t(k) + 1].push_back(out[j]);
        }
        for (int k = std::min(Y.rows - 1, j * sub); k <= std::min(Y.rows - 1, j * sub + sub - 1); ++k) {
            g.after(down[j], last(Y)[size_t(k)]);
            ry[size_t(k) + 1].push_back(down[j]);
        }
        for (int p : {1, 2}) {
            g.after(pl[p].jobs[0][size_t(j)], down[j]);
            for (int k = std::max(0, j - sub + 1); k <= j; ++k) g.after(out[j], last(pl[p])[size_t(k)]);
            for (int k = j; k <= std::min(n - 1, j + 1); ++k) rl[size_t(j) + 1].push_back(pl[p].jobs[0][size_t(k)]);
        }
        for (int k = j; k <= std::min(n - 1, j + sub - 1); ++k) rc[size_t(j) + 1].push_back(out[k]);
    }
    PlaneDec::reuse(g, Y.result(), last(Y), ry);
    for (int p : {1, 2}) PlaneDec::reuse(g, pl[p].result(), last(pl[p]), rc);
    PlaneDec::reuse(g, lds, down, rl);
    g.run(nw);
}

} // namespace

EncodeResult encode(const uint8_t* rgb, int H, int W, double Q, const EncodeOptions& opt) {
    if (!rgb || H < 1 || W < 1 || uint32_t(H) > MAX_DIM_V6 || uint32_t(W) > MAX_DIM_V6 || uint64_t(H) * W > MAX_PIXELS_V6) {
        throw std::invalid_argument("Unsupported or null RGB dimensions");
    }
    if (!std::isfinite(Q) || Q <= 0.0 || Q > 1000.0 || float(Q * Q_SCALE) <= 0.0f) throw std::invalid_argument("Q must be positive and finite");
    const bool c444 = opt.c444 < 0 ? is_screen_img(rgb, H, W) : opt.c444 != 0;
    const bool quick = opt.fast || opt.realtime;

    Header hd;
    hd.W = W; hd.H = H; hd.Q = float(opt.psnr ? Q : Q * Q_SCALE);
    hd.tools = BUILD_TOOLS & opt.tools & ~(TOOL_C444 | TOOL_LOSSLESS);
    if (opt.conservative) hd.tools &= CONSERVATIVE_TOOLS;
    if (quick) hd.tools &= ~TOOL_BT;
    if (opt.realtime) hd.tools &= ~(TOOL_MTS | TOOL_ALF);
    if (opt.psnr) hd.tools &= ~TOOL_AQ;
    if (c444) hd.tools |= TOOL_C444; else hd.tools &= ~TOOL_SCC;
    // Next to ALF, CDEF gave photos no better SSIM or SSIMULACRA2 (0.3% on PSNR) and costs a fifth of the decoding time
    if (!opt.psnr && !c444 && (hd.tools & TOOL_ALF)) hd.tools &= ~TOOL_CDEF;
    if (quick) hd.min_luma = hd.min_chroma = 8;
    if (!opt.psnr) { hd.qm = QM_LUMA; hd.qm_c = QM_CHROMA; hd.chroma_q = CHROMA_Q; }
    const int ch = c444 ? H : (H + 1) / 2, cw = c444 ? W : (W + 1) / 2;
    const int max_t = opt.threads > 0 ? std::min(16, opt.threads) : 8;
    SideInfo side;
    std::vector<std::vector<uint8_t>> bands[3];
    Plane src[3], rec[3], lds;
    for (int pid = 0; pid < 3; ++pid) {
        auto& p = side.p[pid];
        p.H = pad_to_ctu(pid ? ch : H); p.W = pad_to_ctu(pid ? cw : W);
        src[pid].init(p.H, p.W);
    }
    parallel_for(max_t, side.p[0].H / 64, [&](int, int k) {
        rgb2ycc_rows(rgb, W, k * 64, std::min(H, k * 64 + 64), src[0].at(0, 0), src[0].stride);
        if (k * 64 < ch) rgb2cc_rows(rgb, H, W, !c444, k * 64, std::min(ch, k * 64 + 64), src[1].at(0, 0), src[2].at(0, 0), src[1].stride);
    });
    for (int pid = 0; pid < 3; ++pid) {
        Plane& s = src[pid];
        const int h = pid ? ch : H, w = pid ? cw : W;
        for (int y = 0; y < s.H; ++y) {
            if (y >= h) std::memcpy(s.at(y, 0), s.at(h - 1, 0), size_t(s.W) * sizeof(float));
            else std::fill(s.at(y, w), s.at(y, s.W), *s.at(y, w - 1));
        }
    }

    auto code_plane = [&](int pid, int threads) {
        auto& p = side.p[pid];
        PlaneParams pp = make_plane_params(hd, pid);
        add_encoder_params(pp, quick, opt.realtime, opt.psnr);
        std::vector<float> act8;
        const int8_t* dqp = nullptr;
        if (pid == 0 && !opt.psnr) {
            auto map = build_aq_map(src[0], H, W, act8, pp.avg_act);
            if (pp.has(TOOL_AQ)) { side.dqp = std::move(map); dqp = side.dqp.data(); }
            pp.act8 = act8.data(); pp.act8_stride = p.W / 8;
        }
        bands[pid] = encode_plane(src[pid], pid ? &lds : nullptr, pp, dqp, threads, rec[pid]);
        if (pp.has(TOOL_CDEF)) p.cdef = fit_cdef(rec[pid], src[pid], pp, threads);
        if (pp.has(TOOL_ALF)) fit_alf(rec[pid], src[pid], pp, p, threads);
        src[pid] = {};
    };
    code_plane(0, max_t);
    lds.init(side.p[1].H, side.p[1].W);
    parallel_for(max_t, lds.H / 64, [&](int, int k) {
        for (int y = k * 64; y < k * 64 + 64; ++y)
            luma_for_chroma([&](int r) { return rec[0].at(r, 0); }, rec[0].H, rec[0].W, lds.W, c444, y, lds.at(y, 0));
    });
    if (!opt.recon) rec[0] = {};
    parallel_for(max_t, 2, [&](int, int k) { code_plane(1 + k, std::max(1, max_t / 2)); });

    EncodeResult res;
    res.H = H; res.W = W;
    write_header(res.data, hd);
    SideWriter sw;
    code_side_info(sw, side, hd.tools);
    sw.st.finish();
    write_varint(res.data, sw.st.out.size());
    res.data.insert(res.data.end(), sw.st.out.begin(), sw.st.out.end());
    for (const auto& bs : bands) {
        for (const auto& b : bs) write_varint(res.data, b.size());
        for (const auto& b : bs) res.data.insert(res.data.end(), b.begin(), b.end());
    }

    if (c444 && (BUILD_TOOLS & TOOL_LOSSLESS) && (opt.tools & TOOL_LOSSLESS)) {
        // Flat graphics are often smaller without any loss
        codec_ll::EncodeOptions lopt;
        lopt.fast = opt.fast;
        lopt.threads = opt.threads;
        const auto ll = codec_ll::encode(rgb, H, W, lopt);
        if (14 + ll.size() < res.data.size()) {
            hd.tools = TOOL_LOSSLESS;
            res.data.clear();
            write_header(res.data, hd);
            res.data.insert(res.data.end(), ll.begin(), ll.end());
            res.is_ll = true;
        }
    }
    if (opt.recon) {
        res.recon_rgb.resize(size_t(H) * W * 3);
        if (res.is_ll) std::memcpy(res.recon_rgb.data(), rgb, res.recon_rgb.size());
        else parallel_for(max_t, (H + 63) / 64, [&](int, int k) {
            output_rows([&](int r) { return rec[0].at(r, 0); }, [&](int r) { return rec[1].at(r, 0); }, [&](int r) { return rec[2].at(r, 0); },
                        ch, cw, W, c444, k * 64, std::min(H, k * 64 + 64), res.recon_rgb.data());
        });
    }
    return res;
}

std::vector<uint8_t> decode(const uint8_t* blob, size_t len, int& out_H, int& out_W, int threads) {
    if (!blob) throw std::invalid_argument("Not a V6 stream");
    Reader in{blob, len};
    const Header hd = read_header(in);
    const int H = out_H = hd.H, W = out_W = hd.W;
    if (hd.tools & TOOL_LOSSLESS) {
        int lh = 0, lw = 0;
        auto px = codec_ll::decode(in.p, in.left, lh, lw, threads);
        if (lh != H || lw != W) throw std::invalid_argument("Lossless part has another size");
        return px;
    }
    const bool c444 = (hd.tools & TOOL_C444) != 0;
    SideInfo side;
    for (int pid = 0; pid < 3; ++pid) {
        side.p[pid].H = pad_to_ctu(pid && !c444 ? (H + 1) / 2 : H);
        side.p[pid].W = pad_to_ctu(pid && !c444 ? (W + 1) / 2 : W);
    }
    SideReader sr;
    const size_t side_len = in.varint();
    sr.st.init(in.take(side_len), side_len);
    code_side_info(sr, side, hd.tools);

    PlaneDec pl[3];
    for (int pid = 0; pid < 3; ++pid) {
        PlaneDec& w = pl[pid];
        w.H = side.p[pid].H; w.W = side.p[pid].W;
        w.pp = make_plane_params(hd, pid);
        w.side = &side.p[pid];
        w.dqp = pid == 0 && (hd.tools & TOOL_AQ) ? side.dqp.data() : nullptr;
        w.bands.resize(size_t(band_count(w.H / 64, hd.tools)));
        for (auto& b : w.bands) b.len = in.varint();
        for (auto& b : w.bands) b.ptr = in.take(b.len);
    }
    if (in.left != 0) throw std::invalid_argument("Unexpected data after the V6 stream");
    std::vector<uint8_t> rgb(size_t(H) * W * 3);
    decode_planes(pl, H, W, c444, threads > 0 ? std::min(16, threads) : 8, rgb.data());
    return rgb;
}

} // namespace codec6
