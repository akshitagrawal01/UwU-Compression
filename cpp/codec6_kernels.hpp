#pragma once
// Pixel work of the lossy codec in float32 with GCC/Clang vector types: one version for every CPU. The order
// of the operations is part of the format, and nothing may be compiled to fused multiply-add.

#include "codec6_tables.hpp"
#include "codec6_coder.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wpsabi"  // vectors are only passed to functions that are always inlined
#endif

namespace codec6 {

#define V6_INLINE inline __attribute__((always_inline))

typedef float F8 __attribute__((vector_size(32)));
typedef float F4 __attribute__((vector_size(16)));
typedef int32_t I8 __attribute__((vector_size(32)));
typedef int32_t I4 __attribute__((vector_size(16)));
typedef uint8_t B32 __attribute__((vector_size(32)));
typedef int64_t L4 __attribute__((vector_size(32)));
typedef int64_t L2 __attribute__((vector_size(16)));

template <class V> constexpr int LANES = int(sizeof(V) / sizeof(float));
template <class V> V6_INLINE V load(const float* p) { V v; std::memcpy(&v, p, sizeof(V)); return v; }
template <class V> V6_INLINE void store(float* p, V v) { std::memcpy(p, &v, sizeof(V)); }
V6_INLINE F8 splat8(float x) { return F8{x, x, x, x, x, x, x, x}; }
V6_INLINE F4 splat4(float x) { return F4{x, x, x, x}; }
template <class V> V6_INLINE V splat(float x) {
    if constexpr (LANES<V> == 8) return splat8(x); else return splat4(x);
}
V6_INLINE F8 reversed(F8 v) { return __builtin_shufflevector(v, v, 7, 6, 5, 4, 3, 2, 1, 0); }
V6_INLINE F4 reversed(F4 v) { return __builtin_shufflevector(v, v, 3, 2, 1, 0); }
V6_INLINE F8 vabs(F8 v) { return (F8)((I8)v & 0x7FFFFFFF); }
V6_INLINE F4 vabs(F4 v) { return (F4)((I4)v & 0x7FFFFFFF); }
template <class V> V6_INLINE V vmax(V a, V b) { return a > b ? a : b; }
template <class V> V6_INLINE V vmin(V a, V b) { return a < b ? a : b; }
V6_INLINE float hsum(F4 v) { return (v[0] + v[2]) + (v[1] + v[3]); }
V6_INLINE float hsum(F8 v) {
    return hsum(__builtin_shufflevector(v, v, 0, 1, 2, 3) + __builtin_shufflevector(v, v, 4, 5, 6, 7));
}
V6_INLINE bool any(I8 m) {
#if defined(__AVX2__)
    return _mm256_movemask_ps((__m256)m) != 0;
#else
    const L4 v = (L4)m;
    return ((v[0] | v[1]) | (v[2] | v[3])) != 0;
#endif
}

V6_INLINE unsigned mask_bits(I8 m) {  // one bit per lane
#if defined(__AVX2__)
    return unsigned(_mm256_movemask_ps((__m256)m));
#else
    unsigned r = 0;
    for (int k = 0; k < 8; ++k) r |= unsigned(m[k] & 1) << k;
    return r;
#endif
}

// ================================================================ Transforms

struct Basis { const float *m, *t; bool sym; };  // basis vectors in rows and in columns; sym: DCT-II

inline Basis basis(int N, int dst) {
    const auto& T = tbl();
    const int l = bit_len(N) - 1;
    if (dst) return {T.DST_M[l].data(), T.DST_T[l].data(), false};
    return {T.DCT_M[l].data(), T.DCT_T[l].data(), true};
}

// tmp = M^T * c over the nr x nc coefficients that may be nonzero. The even and odd rows of a DCT-II are
// summed separately, which gives two output rows at once.
template <class V, int U>
V6_INLINE void inv_cols(const Basis& B, int N, const float* c, int W, int nr, int nc, float* tmp) {
    const int rows = B.sym ? N / 2 : N;
    for (int r = 0; r < rows; r += U) {
        for (int k = 0; k < nc; k += LANES<V>) {
            V e[U]{}, o[U]{};
            for (int j = 0; j < nr; j += B.sym ? 2 : 1) {
                const V b = load<V>(c + j * W + k);
                for (int u = 0; u < U; ++u) e[u] += b * B.m[j * N + r + u];
            }
            if (!B.sym) {
                for (int u = 0; u < U; ++u) store(tmp + (r + u) * W + k, e[u]);
                continue;
            }
            for (int j = 1; j < nr; j += 2) {
                const V b = load<V>(c + j * W + k);
                for (int u = 0; u < U; ++u) o[u] += b * B.m[j * N + r + u];
            }
            for (int u = 0; u < U; ++u) {
                store(tmp + (r + u) * W + k, e[u] + o[u]);
                store(tmp + (N - 1 - r - u) * W + k, e[u] - o[u]);
            }
        }
    }
}

// out = tmp * M for U rows at a time; with Half the right half comes from the symmetry.
template <class V, int W, bool Half, int U>
V6_INLINE void inv_rows(const float* m, const float* tmp, int H, int nc, float* out) {
    constexpr int L = LANES<V>, K = (Half ? W / 2 : W) / L;
    for (int r = 0; r < H; r += U) {
        V e[U][K]{}, o[U][K]{};
        for (int k = 0; k < nc; k += Half ? 2 : 1)
            for (int i = 0; i < K; ++i) {
                const V b = load<V>(m + k * W + i * L);
                for (int u = 0; u < U; ++u) e[u][i] += b * tmp[(r + u) * W + k];
            }
        if constexpr (Half) {
            for (int k = 1; k < nc; k += 2)
                for (int i = 0; i < K; ++i) {
                    const V b = load<V>(m + k * W + i * L);
                    for (int u = 0; u < U; ++u) o[u][i] += b * tmp[(r + u) * W + k];
                }
        }
        for (int u = 0; u < U; ++u)
            for (int i = 0; i < K; ++i) {
                float* d = out + (r + u) * W;
                store(d + i * L, e[u][i] + o[u][i]);
                if constexpr (Half) store(d + W - (i + 1) * L, reversed(e[u][i] - o[u][i]));
            }
    }
}

// Inverse 2D transform; coefficients outside the first nr rows and nc columns are zero.
inline void inv_tx(const float* c, int nr, int nc, float* out, float* tmp, int Hb, int Wb, int tx) {
    const Basis v = basis(Hb, tx & 1), h = basis(Wb, tx >> 1);
    if (Wb == 4) {
        if (Hb == 4) inv_cols<F4, 2>(v, Hb, c, Wb, nr, nc, tmp);
        else inv_cols<F4, 4>(v, Hb, c, Wb, nr, nc, tmp);
    } else if (Hb == 4) {
        inv_cols<F8, 2>(v, Hb, c, Wb, nr, nc, tmp);
    } else {
        inv_cols<F8, 4>(v, Hb, c, Wb, nr, nc, tmp);
    }
    switch (Wb) {
        case 4: inv_rows<F4, 4, false, 4>(h.m, tmp, Hb, nc, out); break;
        case 8: inv_rows<F8, 8, false, 4>(h.m, tmp, Hb, nc, out); break;
        case 16:
            if (h.sym) inv_rows<F8, 16, true, 4>(h.m, tmp, Hb, nc, out);
            else inv_rows<F8, 16, false, 4>(h.m, tmp, Hb, nc, out);
            break;
        case 32: inv_rows<F8, 32, true, 4>(h.m, tmp, Hb, nc, out); break;
        default: inv_rows<F8, 64, true, 2>(h.m, tmp, Hb, nc, out); break;
    }
}

// Forward transform, encoder only: tmp = M * x, first nj rows.
template <class V>
V6_INLINE void fwd_cols_v(const Basis& B, const float* x, int N, int W, int nj, float* tmp, float* fold) {
    if (!B.sym) {
        for (int j = 0; j < nj; j += 4)
            for (int c = 0; c < W; c += LANES<V>) {
                V a[4]{};
                for (int r = 0; r < N; ++r) {
                    const V b = load<V>(x + r * W + c);
                    for (int u = 0; u < 4; ++u) a[u] += b * B.m[(j + u) * N + r];
                }
                for (int u = 0; u < 4; ++u) store(tmp + (j + u) * W + c, a[u]);
            }
        return;
    }
    const int h = N / 2;
    float* dif = fold + h * W;
    for (int r = 0; r < h; ++r)
        for (int c = 0; c < W; c += LANES<V>) {
            const V a = load<V>(x + r * W + c), b = load<V>(x + (N - 1 - r) * W + c);
            store(fold + r * W + c, a + b);
            store(dif + r * W + c, a - b);
        }
    for (int j = 0; j < nj; j += 4)
        for (int c = 0; c < W; c += LANES<V>) {
            V a0{}, a1{}, a2{}, a3{};
            const float* m = B.m + j * N;
            for (int r = 0; r < h; ++r) {
                const V s = load<V>(fold + r * W + c), d = load<V>(dif + r * W + c);
                a0 += s * m[r]; a1 += d * m[N + r]; a2 += s * m[2 * N + r]; a3 += d * m[3 * N + r];
            }
            store(tmp + j * W + c, a0); store(tmp + (j + 1) * W + c, a1);
            store(tmp + (j + 2) * W + c, a2); store(tmp + (j + 3) * W + c, a3);
        }
}

V6_INLINE F8 splat_pair8(const float* p) { int64_t q; std::memcpy(&q, p, 8); return (F8)L4{q, q, q, q}; }
V6_INLINE F4 splat_pair4(const float* p) { int64_t q; std::memcpy(&q, p, 8); return (F4)L2{q, q}; }

// out = tmp * M^T, first nk columns. For a DCT-II sum and difference of mirrored samples go into one pair,
// so that even and odd coefficients are made together.
template <class V, int W, int U>
V6_INLINE void fwd_rows_v(const Basis& B, const float* tmp, int nj, int nk, float* out) {
    constexpr int L = LANES<V>;
    for (int j = 0; j < nj; j += U) {
        if (!B.sym) {
            for (int k = 0; k < W; k += L) {
                V a[U]{};
                for (int c = 0; c < W; ++c) {
                    const V b = load<V>(B.t + c * W + k);
                    for (int u = 0; u < U; ++u) a[u] += b * tmp[(j + u) * W + c];
                }
                for (int u = 0; u < U; ++u) store(out + (j + u) * W + k, a[u]);
            }
            continue;
        }
        alignas(32) float sd[U][W];
        for (int u = 0; u < U; ++u) {
            const float* x = tmp + (j + u) * W;
            for (int c = 0; c < W / 2; ++c) {
                sd[u][2 * c] = x[c] + x[W - 1 - c];
                sd[u][2 * c + 1] = x[c] - x[W - 1 - c];
            }
        }
        for (int k = 0; k < nk; k += L) {
            V a[U]{};
            for (int c = 0; c < W / 2; ++c) {
                const V b = load<V>(B.t + c * W + k);
                for (int u = 0; u < U; ++u) {
                    if constexpr (L == 8) a[u] += b * splat_pair8(sd[u] + 2 * c);
                    else a[u] += b * splat_pair4(sd[u] + 2 * c);
                }
            }
            for (int u = 0; u < U; ++u) store(out + (j + u) * W + k, a[u]);
        }
    }
}

inline void fwd_cols(const float* x, float* tmp, float* fold, int Hb, int Wb, int dst) {
    const Basis v = basis(Hb, dst);
    if (Wb == 4) fwd_cols_v<F4>(v, x, Hb, Wb, Hb, tmp, fold);
    else fwd_cols_v<F8>(v, x, Hb, Wb, Hb, tmp, fold);
}

inline void fwd_rows(const float* tmp, float* out, int Hb, int Wb, int dst) {
    const Basis h = basis(Wb, dst);
    switch (Wb) {
        case 4: fwd_rows_v<F4, 4, 4>(h, tmp, Hb, 4, out); break;
        case 8: fwd_rows_v<F8, 8, 4>(h, tmp, Hb, 8, out); break;
        case 16: fwd_rows_v<F8, 16, 4>(h, tmp, Hb, 16, out); break;
        case 32: fwd_rows_v<F8, 32, 4>(h, tmp, Hb, 32, out); break;
        default: fwd_rows_v<F8, 64, 4>(h, tmp, Hb, 64, out); break;
    }
}

// Sum of absolute 4x4 Hadamard coefficients of a - b, divided by 4.
template <class V>
V6_INLINE V satd4_v(V r0, V r1, V r2, V r3) {
    const V a0 = r0 + r1, a1 = r2 + r3, a2 = r0 - r1, a3 = r2 - r3;
    const V v0 = a0 + a1, v1 = a0 - a1, v2 = a2 + a3, v3 = a2 - a3;
    V t0, t1, t2, t3, c0, c1, c2, c3;
    if constexpr (LANES<V> == 8) {
        t0 = __builtin_shufflevector(v0, v1, 0, 8, 1, 9, 4, 12, 5, 13); t1 = __builtin_shufflevector(v0, v1, 2, 10, 3, 11, 6, 14, 7, 15);
        t2 = __builtin_shufflevector(v2, v3, 0, 8, 1, 9, 4, 12, 5, 13); t3 = __builtin_shufflevector(v2, v3, 2, 10, 3, 11, 6, 14, 7, 15);
        c0 = __builtin_shufflevector(t0, t2, 0, 1, 8, 9, 4, 5, 12, 13); c1 = __builtin_shufflevector(t0, t2, 2, 3, 10, 11, 6, 7, 14, 15);
        c2 = __builtin_shufflevector(t1, t3, 0, 1, 8, 9, 4, 5, 12, 13); c3 = __builtin_shufflevector(t1, t3, 2, 3, 10, 11, 6, 7, 14, 15);
    } else {
        t0 = __builtin_shufflevector(v0, v1, 0, 4, 1, 5); t1 = __builtin_shufflevector(v0, v1, 2, 6, 3, 7);
        t2 = __builtin_shufflevector(v2, v3, 0, 4, 1, 5); t3 = __builtin_shufflevector(v2, v3, 2, 6, 3, 7);
        c0 = __builtin_shufflevector(t0, t2, 0, 1, 4, 5); c1 = __builtin_shufflevector(t0, t2, 2, 3, 6, 7);
        c2 = __builtin_shufflevector(t1, t3, 0, 1, 4, 5); c3 = __builtin_shufflevector(t1, t3, 2, 3, 6, 7);
    }
    // |x + y| + |x - y| = 2 * max(|x|, |y|)
    return vmax(vabs(c0 + c1), vabs(c2 + c3)) + vmax(vabs(c0 - c1), vabs(c2 - c3));
}

template <class V>
V6_INLINE float satd_v(const float* a, int as, const float* b, int bs, int Hb, int Wb) {
    V acc{};
    for (int y = 0; y < Hb; y += 4, a += 4 * as, b += 4 * bs)
        for (int x = 0; x < Wb; x += LANES<V>)
            acc += satd4_v<V>(load<V>(a + x) - load<V>(b + x), load<V>(a + as + x) - load<V>(b + bs + x),
                              load<V>(a + 2 * as + x) - load<V>(b + 2 * bs + x), load<V>(a + 3 * as + x) - load<V>(b + 3 * bs + x));
    return hsum(acc) * 0.5f;
}

inline float satd(const float* a, int as, const float* b, int bs, int Hb, int Wb) {
    return Wb == 4 ? satd_v<F4>(a, as, b, bs, Hb, Wb) : satd_v<F8>(a, as, b, bs, Hb, Wb);
}

// out = a - b as a dense block; returns the sum of squares.
template <class V>
V6_INLINE float residual_v(const float* a, int as, const float* b, float* out, int Hb, int Wb) {
    V acc{};
    for (int y = 0; y < Hb; ++y)
        for (int x = 0; x < Wb; x += LANES<V>) {
            const V d = load<V>(a + y * as + x) - load<V>(b + y * Wb + x);
            store(out + y * Wb + x, d);
            acc += d * d;
        }
    return hsum(acc);
}

inline float residual(const float* a, int as, const float* b, float* out, int Hb, int Wb) {
    return Wb == 4 ? residual_v<F4>(a, as, b, out, Hb, Wb) : residual_v<F8>(a, as, b, out, Hb, Wb);
}

// ================================================================ Rate-distortion optimized quantization

struct QuantParams {
    float Q = 0.0f, lam = 0.0f;
    float lam_dR[512]{};    // lambda * extra bits of level k over k - 1
    float log2_tab[4097]{};
};

// Quantizes c * qn * scale (a flat step Q) and returns the last scan position, or -1. lk scales lambda for this block.
inline int rdoq(const float* c, const float* qn, float scale, const QuantParams& qp, int n2, int scan_id,
                float lk, int32_t* q, float* cs, int32_t* nz_idx, float* out_dist) {
    const float Q = qp.Q, inv_s = 1.0f / Q, zt = 0.5f * Q + 0.5f * qp.lam_dR[1] * lk * inv_s;
    // Scan positions of the nonzero levels as a bit set, so that they come out in scan order
    uint64_t set[64];
    std::memset(set, 0, size_t(n2 + 63) / 64 * 8);
    const uint16_t* order = tbl().SCAN_POS[scan_id].data();
    F8 acc{};
    for (int i = 0; i < n2; i += 8) {
        const F8 v = load<F8>(c + i) * load<F8>(qn + i) * scale, a = vabs(v);
        store(cs + i, v);
        if (!any(a > splat8(zt))) {
            acc += v * v;
            std::memset(q + i, 0, 32);
            continue;
        }
        const F8 lim = vmin(a * inv_s + 0.5f, splat8(1e6f));
        I8 lev = __builtin_convertvector(lim, I8);
        F8 d = a - __builtin_convertvector(lev, F8) * Q, dR;
        for (int k = 0; k < 8; ++k) dR[k] = qp.lam_dR[std::min(lev[k], 511)];
        const I8 down = (Q * (2.0f * d + Q) < dR * lk) & (lev > 0);
        lev += down;
        d += (F8)((I8)splat8(Q) & down);
        acc += d * d;
        const I8 neg = v < 0.0f, out = (lev ^ neg) - neg;
        std::memcpy(q + i, &out, 32);
        for (unsigned m = mask_bits(lev > 0); m; m &= m - 1) {
            const int k = order[i + std::countr_zero(m)];
            set[k >> 6] |= 1ull << (k & 63);
        }
    }
    float dist = hsum(acc);
    const ScanPos* sc = tbl().SCAN[scan_id].data();
    int nnz = 0;
    for (int w = 0; w < (n2 + 63) / 64; ++w)
        for (uint64_t m = set[w]; m; m &= m - 1) nz_idx[nnz++] = w * 64 + std::countr_zero(m);
    for (int t = nnz - 1; t >= 0; --t) {
        const int k = nz_idx[t], i = sc[k].pos;
        if (std::abs(q[i]) > 1) break;
        const int prev = t > 0 ? nz_idx[t - 1] : -1;
        const float a = std::abs(cs[i]), dD = a * a - (a - Q) * (a - Q);
        const float dR = 3.0f + 0.5f * float(k - prev - 1) + 0.6f * (qp.log2_tab[k + 1] - qp.log2_tab[prev + 2]);
        if (dD >= qp.lam * lk * dR) break;
        q[i] = 0; dist += dD; --nnz;
    }
    *out_dist = dist;
    return nnz > 0 ? nz_idx[nnz - 1] : -1;
}

// ================================================================ Intra prediction

// The pixels around a block in one line: index 0 is the corner, 1.. the row above and to the right of it,
// -1.. the column to the left and below. Also reversed and smoothed.
struct Refs {
    static constexpr int MID = 144;
    alignas(32) float buf[2][2][2 * MID];
    int ml = 0;        // Hb + Wb pixels on each side
    float dc = 0.0f;
    bool fine = false;  // TOOL_FINE
    float* line(bool smooth, bool rev) { return buf[smooth][rev] + MID; }
    const float* line(bool smooth, bool rev) const { return buf[smooth][rev] + MID; }

    void smooth() {
        const float* a = line(false, false);
        float* f = line(true, false);
        for (int i = 1 - ml; i < ml; ++i) f[i] = 0.25f * (a[i - 1] + 2.0f * a[i] + a[i + 1]);
        f[ml] = f[ml + 1] = a[ml]; f[-ml] = f[-ml - 1] = a[-ml];
    }
    void reverse(bool smooth) {
        const float* a = line(smooth, false);
        float* r = line(smooth, true);
        for (int i = -ml - 1; i <= ml + 1; ++i) r[i] = a[-i];
    }
};

// Smallest unit of the block map: 0 = not decoded yet, else mode + 1.
constexpr int MAP_UNIT = 4;

// p and mp point to the block at (y, x) in the plane and in the block map; W is the plane width. The part
// below left is only used inside the same CTU, everything else as soon as it is decoded.
inline void fill_refs(Refs& R, const float* p, int stride, const uint8_t* mp, int ms, int y, int x, int Hb, int Wb, int W) {
    const bool ht = y > 0, hl = x > 0;
    float* a = R.line(false, false);
    float* T = a + 1;
    const float* up = p - stride;
    const int ml = R.ml = Hb + Wb;
    const auto L = [&](int k) -> float& { return a[-1 - k]; };
    float s = 0.0f;
    if (ht) {
        std::memcpy(T, up, size_t(Wb) * 4);
        for (int k = 0; k < Wb; ++k) s += T[k];
        const uint8_t* mu = mp - ms;
        if (x + ml <= W && mu[Wb / MAP_UNIT] && mu[ml / MAP_UNIT - 1]) std::memcpy(T + Wb, up + Wb, size_t(Hb) * 4);
        else std::fill_n(T + Wb, Hb, T[Wb - 1]);
    }
    if (hl) {
        for (int k = 0; k < Hb; ++k) { L(k) = p[ptrdiff_t(k) * stride - 1]; s += L(k); }
        if ((y & 63) + ml <= 64 && mp[Hb / MAP_UNIT * ms - 1] && mp[(ml / MAP_UNIT - 1) * ms - 1]) {
            for (int k = Hb; k < ml; ++k) L(k) = p[ptrdiff_t(k) * stride - 1];
        } else {
            std::fill_n(a - ml, Wb, L(Hb - 1));
        }
    }
    if (ht && hl) a[0] = up[-1];
    else if (ht) { a[0] = T[0]; std::fill_n(a - ml, ml, T[0]); }
    else if (hl) { a[0] = L(0); std::fill_n(T, ml, L(0)); }
    else std::fill_n(a - ml, 2 * ml + 1, 0.0f);
    a[ml + 1] = a[ml]; a[-ml - 1] = a[-ml];
    R.dc = ht || hl ? s / float((ht ? Wb : 0) + (hl ? Hb : 0)) : 0.0f;
}

template <class V>
V6_INLINE void pred_planar(const Refs& R, int Hb, int Wb, float* out) {
    const float *T = R.line(false, false) + 1, *L = T - 2;
    const float ih = 1.0f / float(Hb), iw = 1.0f / float(Wb), tl = T[Wb - 1], ll = L[-(Hb - 1)];
    alignas(32) float wh[64], base[64];
    for (int c = 0; c < Wb; ++c) { wh[c] = float(c + 1) * iw; base[c] = wh[c] * tl; }
    for (int r = 0; r < Hb; ++r) {
        const float wv = float(r + 1) * ih, lr = L[-r], b = wv * ll, wt = 1.0f - wv;
        for (int c = 0; c < Wb; c += LANES<V>) {
            const V w = load<V>(wh + c);
            const V h = (1.0f - w) * lr + load<V>(base + c), v = load<V>(T + c) * wt + b;
            store(out + r * Wb + c, 0.5f * (h + v));
        }
    }
}

template <class V>
V6_INLINE void pred_paeth(const Refs& R, int Hb, int Wb, float* out) {
    const float *T = R.line(false, false) + 1, *L = T - 2;
    const V C = splat<V>(T[-1]);
    for (int r = 0; r < Hb; ++r) {
        const V l = splat<V>(L[-r]);
        for (int c = 0; c < Wb; c += LANES<V>) {
            const V t = load<V>(T + c), b = t + l - C;
            const V pt = vabs(b - t), pl = vabs(b - l), pc = vabs(b - C);
            const V tc = pt <= pc ? t : C;
            store(out + r * Wb + c, ((pl <= pt) & (pl <= pc)) ? l : tc);
        }
    }
}

V6_INLINE void transpose8(const float* a, int as, float* b, int bs) {
    F8 r[8], t[8];
    for (int i = 0; i < 8; ++i) r[i] = load<F8>(a + i * as);
    for (int i = 0; i < 8; i += 2) {
        t[i] = __builtin_shufflevector(r[i], r[i + 1], 0, 8, 1, 9, 4, 12, 5, 13);
        t[i + 1] = __builtin_shufflevector(r[i], r[i + 1], 2, 10, 3, 11, 6, 14, 7, 15);
    }
    for (int i = 0; i < 8; i += 4) {
        r[i] = __builtin_shufflevector(t[i], t[i + 2], 0, 1, 8, 9, 4, 5, 12, 13);
        r[i + 1] = __builtin_shufflevector(t[i], t[i + 2], 2, 3, 10, 11, 6, 7, 14, 15);
        r[i + 2] = __builtin_shufflevector(t[i + 1], t[i + 3], 0, 1, 8, 9, 4, 5, 12, 13);
        r[i + 3] = __builtin_shufflevector(t[i + 1], t[i + 3], 2, 3, 10, 11, 6, 7, 14, 15);
    }
    for (int i = 0; i < 4; ++i) {
        store(b + i * bs, __builtin_shufflevector(r[i], r[i + 4], 0, 1, 2, 3, 8, 9, 10, 11));
        store(b + (i + 4) * bs, __builtin_shufflevector(r[i], r[i + 4], 4, 5, 6, 7, 12, 13, 14, 15));
    }
}

// Directions 2..34 like in HEVC; hm >= 18 predicts from the row above, the others from the left column.
// Between two pixels: linear, or with TOOL_FINE cubic (Catmull-Rom, sharper) on the line that is not smoothed.
inline void pred_angular(const Refs& R, bool smooth, int hm, int Hb, int Wb, float* out) {
    const bool vert = hm >= 18;
    const int a = ANG[hm - 2], rows = vert ? Hb : Wb, cols = vert ? Wb : Hb;
    const float* ref = R.line(smooth, !vert);
    alignas(32) float ext[2 * Refs::MID], tmp[64 * 64];
    const int lo = (rows * a) >> 5;
    if (lo < -1) {
        float* e = ext + Refs::MID;
        std::memcpy(e, ref, size_t(cols + 3) * 4);
        const int inv = tbl().INV_ARR[-a];
        for (int k = lo - 1; k < 0; ++k) e[k] = ref[-std::min(((-k) * inv + 128) >> 8, R.ml)];
        ref = e;
    }
    float* dst = vert ? out : tmp;
    for (int r = 0; r < rows; ++r, dst += cols) {
        const int pos = (r + 1) * a;
        const float f1 = float(pos & 31) * 0.03125f, f0 = 1.0f - f1;
        const float* s = ref + 1 + (pos >> 5);
        if (R.fine && !smooth && f1 > 0.0f) {
            const float t2 = f1 * f1, t3 = t2 * f1;
            const float g0 = -0.5f * (t3 - 2.0f * t2 + f1), g1 = 1.5f * t3 - 2.5f * t2 + 1.0f, g3 = -0.5f * (t2 - t3), g2 = 1.0f - g0 - g1 - g3;
            const auto cubic = [&]<class V>(V, int c) {
                store(dst + c, load<V>(s + c - 1) * g0 + load<V>(s + c) * g1 + load<V>(s + c + 1) * g2 + load<V>(s + c + 2) * g3);
            };
            if (cols == 4) cubic(F4{}, 0);
            else for (int c = 0; c < cols; c += 8) cubic(F8{}, c);
        } else if (cols == 4) store(dst, load<F4>(s) * f0 + load<F4>(s + 1) * f1);
        else for (int c = 0; c < cols; c += 8) store(dst + c, load<F8>(s + c) * f0 + load<F8>(s + c + 1) * f1);
    }
    if (vert) return;
    if (Hb == 4 || Wb == 4) {
        for (int r = 0; r < Hb; ++r)
            for (int c = 0; c < Wb; ++c) out[r * Wb + c] = tmp[c * Hb + r];
    } else {
        for (int r = 0; r < Hb; r += 8)
            for (int c = 0; c < Wb; c += 8) transpose8(tmp + c * Hb + r, Hb, out + r * Wb + c, Wb);
    }
}

// TOOL_FINE: DC, planar, straight down (27) and straight across (11) lean towards the pixels next to the block: the weight
// of a pixel at distance k is 1/2 at the edge and halves every 1, 2 or 4 pixels, depending on the block size.
inline void edge_blend(const Refs& R, int m, int Hb, int Wb, float* out) {
    const float* a = R.line(false, false);
    const int scale = (std::bit_width(unsigned(Hb)) + std::bit_width(unsigned(Wb)) - 4) >> 2;
    const int reach = 3 << scale;  // the weights are 0 from here on
    const int nr = std::min(Hb, reach), nc = std::min(Wb, reach);
    float w[64]{};
    for (int k = 0; k < std::max(nr, nc); ++k) w[k] = float(32 >> ((k << 1) >> scale)) * 0.015625f;
    if (m == 27) {
        for (int r = 0; r < Hb; ++r)
            for (int c = 0; c < nc; ++c) out[r * Wb + c] += w[c] * (a[-1 - r] - a[0]);
    } else if (m == 11) {
        for (int r = 0; r < nr; ++r)
            for (int c = 0; c < Wb; ++c) out[r * Wb + c] += w[r] * (a[1 + c] - a[0]);
    } else {
        for (int r = 0; r < Hb; ++r) {
            const float wt = r < nr ? w[r] : 0.0f, l = a[-1 - r];
            for (int c = 0; c < (r < nr ? Wb : nc); ++c)
                out[r * Wb + c] = (1.0f - w[c] - wt) * out[r * Wb + c] + w[c] * l + wt * a[1 + c];
        }
    }
}

inline bool smooth_refs(int m, int si) {
    const int hm = m - 1;
    return std::min(std::abs(hm - 26), std::abs(hm - 10)) > THR_ARR[si];
}

// Modes: 0 DC, 1 planar, 2 Paeth, from 3 on angular. Angular modes need the line of smooth_refs(), and
// the reversed one below mode 19.
inline void predict(const Refs& R, int m, int si, int Hb, int Wb, float* out) {
    if (m == 0) std::fill_n(out, Hb * Wb, R.dc);
    else if (m == 1) { if (Wb == 4) pred_planar<F4>(R, Hb, Wb, out); else pred_planar<F8>(R, Hb, Wb, out); }
    else if (m == 2) { if (Wb == 4) pred_paeth<F4>(R, Hb, Wb, out); else pred_paeth<F8>(R, Hb, Wb, out); }
    else pred_angular(R, smooth_refs(m, si), m - 1, Hb, Wb, out);
    if (R.fine && (m < 2 || m == 11 || m == 27)) edge_blend(R, m, Hb, Wb, out);
}

// Mean of the row above and the column to the left, or of the block itself without neighbours.
inline float cfl_mean(const float* l, int stride, int y, int x, int N) {
    float s = 0.0f;
    if (y == 0 && x == 0) {
        for (int r = 0; r < N; ++r)
            for (int c = 0; c < N; ++c) s += l[ptrdiff_t(r) * stride + c];
        return s / float(N * N);
    }
    if (y > 0) for (int k = 0; k < N; ++k) s += l[k - stride];
    if (x > 0) for (int k = 0; k < N; ++k) s += l[ptrdiff_t(k) * stride - 1];
    return s / float((y > 0 ? N : 0) + (x > 0 ? N : 0));
}

// ================================================================ Colour

inline void ycc2rgb_row(const float* yr, const float* cbr, const float* crr, uint8_t* dst, int W) {
    // The remaining entries of the matrix are 1 or, below 2e-9, left out
    constexpr float RV = INV_BT601[0][2], GU = INV_BT601[1][1], GV = INV_BT601[1][2], BU = INV_BT601[2][1];
    int x = 0;
    const F8 hi = splat8(255.0f), zero{};
    for (; x + 11 <= W; x += 8) {  // writes 32 bytes
        const F8 y = load<F8>(yr + x) + 128.5f, u = load<F8>(cbr + x), v = load<F8>(crr + x);
        const I8 r = __builtin_convertvector(vmin(vmax(y + v * RV, zero), hi), I8);
        const I8 g = __builtin_convertvector(vmin(vmax(y + u * GU + v * GV, zero), hi), I8);
        const I8 b = __builtin_convertvector(vmin(vmax(y + u * BU, zero), hi), I8);
        const B32 p = (B32)(r | (g << 8) | (b << 16));
        const B32 o = __builtin_shufflevector(p, p, 0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, 16, 17, 18, 20, 21, 22,
                                              24, 25, 26, 28, 29, 30, 3, 7, 11, 15, 19, 23, 27, 31);
        std::memcpy(dst + x * 3, &o, 32);
    }
    for (; x < W; ++x) {
        const float y = yr[x] + 128.5f, u = cbr[x], v = crr[x];
        const auto px = [](float f) { return uint8_t(int(f > 0.0f ? (f < 255.0f ? f : 255.0f) : 0.0f)); };
        dst[x * 3] = px(y + v * RV);
        dst[x * 3 + 1] = px(y + u * GU + v * GV);
        dst[x * 3 + 2] = px(y + u * BU);
    }
}

// One output row of 4:2:0 chroma, centred bilinear: near and far are the nearer and the farther chroma row.
inline void up2_row(const float* near, const float* far, float* tmp, float* out, int cw, int W) {
    int c = 0;
    for (; c + 8 <= cw; c += 8) store(tmp + c, load<F8>(near + c) * 0.75f + load<F8>(far + c) * 0.25f);
    for (; c < cw; ++c) tmp[c] = near[c] * 0.75f + far[c] * 0.25f;
    out[0] = tmp[0];
    c = 0;
    const int lim = (W - 1) / 2;  // pairs of output pixels 2c + 1, 2c + 2
    for (; c + 9 <= cw && 2 * c + 17 <= W; c += 8) {
        const F8 a = load<F8>(tmp + c), b = load<F8>(tmp + c + 1);
        const F8 o = a * 0.75f + b * 0.25f, e = a * 0.25f + b * 0.75f;
        store(out + 2 * c + 1, __builtin_shufflevector(o, e, 0, 8, 1, 9, 2, 10, 3, 11));
        store(out + 2 * c + 9, __builtin_shufflevector(o, e, 4, 12, 5, 13, 6, 14, 7, 15));
    }
    for (; c < lim; ++c) {
        const float a = tmp[c], b = tmp[std::min(c + 1, cw - 1)];
        out[2 * c + 1] = a * 0.75f + b * 0.25f;
        out[2 * c + 2] = a * 0.25f + b * 0.75f;
    }
    if (W % 2 == 0) out[W - 1] = tmp[cw - 1];
}

inline void rgb2ycc_rows(const uint8_t* img, int W, int y0, int y1, float* Y, int stride) {
    for (int y = y0; y < y1; ++y) {
        const uint8_t* p = img + size_t(y) * W * 3;
        float* d = Y + ptrdiff_t(y) * stride;
        for (int x = 0; x < W; ++x)
            d[x] = FWD_BT601[0][0] * float(p[3 * x]) + FWD_BT601[0][1] * float(p[3 * x + 1]) + FWD_BT601[0][2] * float(p[3 * x + 2]) - 128.0f;
    }
}

// Chroma rows [y0, y1); with half every pixel is the mean of 2x2.
inline void rgb2cc_rows(const uint8_t* img, int H, int W, bool half, int y0, int y1, float* Cb, float* Cr, int stride) {
    const int cw = half ? (W + 1) / 2 : W;
    for (int y = y0; y < y1; ++y) {
        const uint8_t* p = img + size_t(half ? 2 * y : y) * W * 3;
        const uint8_t* q = half && 2 * y + 1 < H ? p + size_t(W) * 3 : p;
        float *u = Cb + ptrdiff_t(y) * stride, *v = Cr + ptrdiff_t(y) * stride;
        const auto put = [&](int x, float r, float g, float b) {
            u[x] = FWD_BT601[1][0] * r + FWD_BT601[1][1] * g + FWD_BT601[1][2] * b;
            v[x] = FWD_BT601[2][0] * r + FWD_BT601[2][1] * g + FWD_BT601[2][2] * b;
        };
        if (!half) {
            for (int x = 0; x < W; ++x) put(x, p[3 * x], p[3 * x + 1], p[3 * x + 2]);
            continue;
        }
        const auto mean = [&](int i, int j) { return 0.25f * float(p[i] + p[j] + q[i] + q[j]); };
        for (int x = 0; x < W / 2; ++x) put(x, mean(6 * x, 6 * x + 3), mean(6 * x + 1, 6 * x + 4), mean(6 * x + 2, 6 * x + 5));
        if (W & 1) { const int i = 3 * (W - 1); put(cw - 1, mean(i, i), mean(i + 1, i + 1), mean(i + 2, i + 2)); }
    }
}

// ================================================================ Filters
// Both read up to FILTER_PAD pixels around a block; planes repeat their border pixels that far.
constexpr int FILTER_PAD = 4;

inline float cdef_strength(float Q) { return std::min(12.0f, std::max(1.0f, 0.40f * Q)); }

V6_INLINE F8 constrain(F8 d, float s) {
    const F8 a = vabs(d), v = s - 0.5f * a;
    const F8 c = vmax(vmin(a, v), F8{});  // zero from |d| = 2s on
    return (F8)((I8)c | ((I8)d & INT32_MIN));
}

// Directional deringing of one 8x8 block; s and o have their own strides.
inline void cdef_block8(const float* s, int stride, float str, float* o, int os) {
    int best = 0;
    float best_e = 1e30f;
    for (int d = 0; d < 8; ++d) {
        const ptrdiff_t off = ptrdiff_t(CDEF_DY[d]) * stride + CDEF_DX[d];
        F8 acc{};
        for (int r = 0; r < 8; ++r) acc += vabs(load<F8>(s + r * stride) - load<F8>(s + r * stride + off));
        const float e = hsum(acc);
        if (e < best_e) { best_e = e; best = d; }
    }
    const int dy = CDEF_DY[best], dx = CDEF_DX[best];
    const ptrdiff_t o1 = ptrdiff_t(dy) * stride + dx, o2 = 2 * o1;
    const ptrdiff_t ox = ptrdiff_t(std::clamp(-dx, -1, 1)) * stride + std::clamp(dy, -1, 1);
    const float sec = 0.45f * str;
    for (int r = 0; r < 8; ++r) {
        const float* p = s + r * stride;
        const F8 c = load<F8>(p);
        const F8 a = constrain(load<F8>(p + o1) - c, str) + constrain(load<F8>(p - o1) - c, str);
        const F8 b = constrain(load<F8>(p + o2) - c, str) + constrain(load<F8>(p - o2) - c, str);
        const F8 e = constrain(load<F8>(p + ox) - c, sec) + constrain(load<F8>(p - ox) - c, sec);
        store(o + r * os, c + (a * 4.0f + b * 2.0f + e) * 0.0625f);
    }
}

constexpr int ALF_CLASSES = 18, ALF_CELLS = 16;  // classes; 4x4 cells per CTU side

// Class of every 4x4 cell of a CTU: 6 levels of activity times flat/horizontal/vertical, from the
// gradients of the 8x8 pixels around the cell.
inline void alf_classes(const float* p, int stride, uint8_t cls[ALF_CELLS * ALF_CELLS]) {
    float gx[ALF_CELLS + 1][ALF_CELLS + 2], gy[ALF_CELLS + 1][ALF_CELLS + 2];
    for (int g = 0; g <= ALF_CELLS; ++g) {
        F8 ax[9]{}, ay[9]{};
        for (int r = 4 * g - 2; r < 4 * g + 2; ++r) {
            const float* s = p + ptrdiff_t(r) * stride - 2;
            for (int i = 0; i < 9; ++i) {
                ax[i] += vabs(load<F8>(s + 8 * i + 1) - load<F8>(s + 8 * i - 1));
                ay[i] += vabs(load<F8>(s + 8 * i + stride) - load<F8>(s + 8 * i - stride));
            }
        }
        for (int i = 0; i < 9; ++i) {
            const F8 x = ax[i], y = ay[i];
            gx[g][2 * i] = (x[0] + x[2]) + (x[1] + x[3]); gx[g][2 * i + 1] = (x[4] + x[6]) + (x[5] + x[7]);
            gy[g][2 * i] = (y[0] + y[2]) + (y[1] + y[3]); gy[g][2 * i + 1] = (y[4] + y[6]) + (y[5] + y[7]);
        }
    }
    for (int r = 0; r < ALF_CELLS; ++r)
        for (int c = 0; c < ALF_CELLS; ++c) {
            const float x = (gx[r][c] + gx[r][c + 1]) + (gx[r + 1][c] + gx[r + 1][c + 1]);
            const float y = (gy[r][c] + gy[r][c + 1]) + (gy[r + 1][c] + gy[r + 1][c + 1]);
            const float act = x + y;
            const int a = (act >= 32.0f) + (act >= 96.0f) + (act >= 224.0f) + (act >= 480.0f) + (act >= 960.0f);
            cls[r * ALF_CELLS + c] = uint8_t(a * 3 + (x > 2.0f * y ? 1 : y > 2.0f * x ? 2 : 0));
        }
}

// Symmetric Wiener filters of a plane: 12 taps (radius 3) for luma, 6 (radius 2) for chroma, in 1/64.
struct AlfFilter {
    int nf = 0;
    const int *dy = nullptr, *dx = nullptr;
    float w[ALF_CLASSES][13]{};  // the last one belongs to the centre pixel

    AlfFilter(int pid, const uint8_t* use, const int32_t* wq) {
        const auto& T = tbl();
        nf = int((pid ? T.ALF_DY2 : T.ALF_DY3).size());
        dy = (pid ? T.ALF_DY2 : T.ALF_DY3).data(); dx = (pid ? T.ALF_DX2 : T.ALF_DX3).data();
        for (int c = 0; c < ALF_CLASSES; ++c) {
            int sum = 0;
            for (int j = 0; j < nf && use[c]; ++j) { w[c][j] = float(wq[c * nf + j]) / 64.0f; sum += wq[c * nf + j]; }
            w[c][nf] = 1.0f - float(sum) / 32.0f;
        }
    }

    template <int NF>
    V6_INLINE void run(const float* p, int stride, const uint8_t* cls, float* out, int os) const {
        ptrdiff_t off[NF];
        for (int j = 0; j < NF; ++j) off[j] = ptrdiff_t(dy[j]) * stride + dx[j];
        for (int r = 0; r < ALF_CELLS; ++r)
            for (int c = 0; c < ALF_CELLS; c += 2) {
                const float *wa = w[cls[r * ALF_CELLS + c]], *wb = w[cls[r * ALF_CELLS + c + 1]];
                F8 k[NF + 1];
                for (int j = 0; j <= NF; ++j) k[j] = __builtin_shufflevector(splat4(wa[j]), splat4(wb[j]), 0, 1, 2, 3, 4, 5, 6, 7);
                for (int i = 0; i < 4; ++i) {
                    const float* s = p + ptrdiff_t(r * 4 + i) * stride + c * 4;
                    F8 v = load<F8>(s) * k[NF];
                    for (int j = 0; j < NF; ++j) v += (load<F8>(s + off[j]) + load<F8>(s - off[j])) * k[j];
                    store(out + ptrdiff_t(r * 4 + i) * os + c * 4, v);
                }
            }
    }

    // Filters one CTU from p to out.
    void apply(const float* p, int stride, const uint8_t* cls, float* out, int os) const {
        if (nf == 12) run<12>(p, stride, cls, out, os);
        else run<6>(p, stride, cls, out, os);
    }
};

inline bool solve_linear_sys(int n, const double A_in[12][12], const double b_in[12], double x_out[12]) {
    double A[12][12], b[12];
    for (int i = 0; i < n; ++i) {
        b[i] = b_in[i];
        for (int j = 0; j < n; ++j) A[i][j] = A_in[i][j];
    }
    for (int i = 0; i < n; ++i) {
        int piv = i;
        double bv = std::abs(A[i][i]);
        for (int r = i + 1; r < n; ++r) {
            if (std::abs(A[r][i]) > bv) { bv = std::abs(A[r][i]); piv = r; }
        }
        if (bv < 1e-14) return false;
        if (piv != i) {
            for (int c = i; c < n; ++c) std::swap(A[i][c], A[piv][c]);
            std::swap(b[i], b[piv]);
        }
        double inv = 1.0 / A[i][i];
        for (int r = i + 1; r < n; ++r) {
            double f = A[r][i] * inv;
            for (int c = i; c < n; ++c) A[r][c] -= f * A[i][c];
            b[r] -= f * b[i];
        }
    }
    for (int i = n - 1; i >= 0; --i) {
        double s = b[i];
        for (int c = i + 1; c < n; ++c) s -= A[i][c] * x_out[c];
        x_out[i] = s / A[i][i];
    }
    return true;
}

} // namespace codec6
