#pragma once

#include "codec6_tables.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <vector>

namespace codec6 {

// Adaptive bit model: two probabilities of a 0 bit (15 bits, fast and slow) and a use counter. The start
// values and the shifts keep both between 15 and 32753 and their mean between 64 and 32704.
struct Prob { uint16_t p1 = 16384, p2 = 16384; uint8_t n = 0; };

inline uint32_t prob0(const Prob& m) { return (uint32_t(m.p1) + m.p2) >> 1; }

inline void adapt(Prob& m, int b) {
    const int s = 1 + int(std::bit_width(uint32_t(m.n) + 1)), r1 = s < 4 ? s : 4, r2 = s < 7 ? s : 7;
    if (m.n < 31) ++m.n;
    // Rounds towards the old value for both bits
    const int one = -b;
    m.p1 = uint16_t(m.p1 + ((((one & ((1 << r1) - 1)) | (~one & 32768)) - m.p1) >> r1));
    m.p2 = uint16_t(m.p2 + ((((one & ((1 << r2) - 1)) | (~one & 32768)) - m.p2) >> r2));
}

struct EncState {
    uint64_t low = 0;
    uint64_t range = 0xFFFFFFFFULL;
    uint64_t cache = 0;
    uint64_t csize = 1;
    std::vector<uint8_t> out;

    explicit EncState(size_t reserve_bytes = 4096) { out.reserve(reserve_bytes); }

    void reset(size_t reserve_bytes = 4096) {
        low = 0; range = 0xFFFFFFFFULL; cache = 0; csize = 1;
        out.clear();
        if (out.capacity() < reserve_bytes) out.reserve(reserve_bytes);
    }

    inline void shift() {
        if ((low & 0xFFFFFFFFULL) < 0xFF000000ULL || (low >> 32)) {
            uint64_t carry = low >> 32;
            uint64_t t = cache;
            for (;;) {
                out.push_back(static_cast<uint8_t>((t + carry) & 0xFF));
                t = 0xFF;
                if (--csize == 0) break;
            }
            cache = (low >> 24) & 0xFF;
        }
        ++csize;
        low = (low & 0x00FFFFFFULL) << 8;
    }

    inline void norm() {
        while (range < 0x1000000ULL) {
            range = (range << 8) & 0xFFFFFFFFULL;
            shift();
        }
    }

    inline void bit(Prob* P, int i, int b) {
        const uint64_t bound = (range >> 15) * prob0(P[i]);
        if (b) { low += bound; range -= bound; }
        else range = bound;
        adapt(P[i], b);
        norm();
    }

    inline void bypass(int b) {
        uint64_t bound = range >> 1;
        if (b) { low += bound; range -= bound; }
        else { range = bound; }
        norm();
    }

    inline void e_uint(Prob* P, int base, int v) {
        int n = bit_len(v + 1) - 1;
        for (int k = 0; k < n; ++k) bit(P, base + (k < 14 ? k : 14), 1);
        bit(P, base + (n < 14 ? n : 14), 0);
        int r = v + 1 - (1 << n);
        for (int k = n - 1; k >= 0; --k) bypass((r >> k) & 1);
    }

    inline void e_sint(Prob* P, int base, int v) {
        bit(P, base, v != 0 ? 1 : 0);
        if (v) {
            bit(P, base + 1, v < 0 ? 1 : 0);
            e_uint(P, base + 2, std::abs(v) - 1);
        }
    }

    // Ends the stream with as few bytes as possible: the value in [low, low + range) with the most trailing zero
    // bytes, which are then dropped because the decoder reads zeros past the end. The first byte is always 0.
    void finish() {
        for (int k = 32; k > 0; k -= 8) {
            const uint64_t mask = (1ULL << k) - 1, v = (low + mask) & ~mask;
            if (v < low + range) { low = v; break; }
        }
        for (int k = 0; k < 5; ++k) shift();
        out.erase(out.begin());
        while (!out.empty() && out.back() == 0) out.pop_back();
    }
};

// Reads zeros past the end of the data.
struct DecState {
    uint64_t val = 0;            // code value in the upper 32 bits, the next stream bits below
    uint32_t range = 0xFFFFFFFFu;
    int bits = 0;                // stream bits below the code value
    const uint8_t* p = nullptr;
    const uint8_t* end = nullptr;

    void init(const uint8_t* d, size_t n) {
        p = d; end = d + n; val = 0; range = 0xFFFFFFFFu; bits = -32;
        refill();
    }

    void refill() {
        while (bits <= 24) {
            val |= uint64_t(p < end ? *p++ : 0) << (24 - bits);
            bits += 8;
        }
    }

    inline void norm() {
        const int sh = std::countl_zero(range) & 24;
        range <<= sh; val <<= sh; bits -= sh;
        if (bits < 0) refill();
    }

    inline int split(uint32_t bound) {
        const uint64_t v = uint64_t(bound) << 32;
        const int b = val >= v;
        val -= v & -uint64_t(b);
        range = b ? range - bound : bound;
        return b;
    }

    inline int bit(Prob* P, int i) {
        const int b = split((range >> 15) * prob0(P[i]));
        adapt(P[i], b);
        norm();
        return b;
    }

    inline int bypass() {
        const int b = split(range >> 1);
        norm();
        return b;
    }

    inline int d_uint(Prob* P, int base) {
        int n = 0;
        while (n < 22 && bit(P, base + (n < 14 ? n : 14))) ++n;
        int r = 0;
        for (int k = 0; k < n; ++k) r = (r << 1) | bypass();
        return (1 << n) + r - 1;
    }

    inline int d_sint(Prob* P, int base) {
        if (!bit(P, base)) return 0;
        int s = bit(P, base + 1);
        int m = d_uint(P, base + 2) + 1;
        return s ? -m : m;
    }
};

// Cost in bits of both values of every context, for the encoder's decisions: C[2 * context + bit].
inline void bit_costs(const Prob* P, float* C) {
    const float* B = tbl().BITS;
    for (int i = 0; i < NCTX; ++i) {
        const uint32_t p = (prob0(P[i]) + 4) >> 3;
        C[2 * i] = B[p]; C[2 * i + 1] = B[4096 - p];
    }
}

inline float c_bit(const float* C, int i, int b) { return C[2 * i + b]; }

inline float c_uint(const float* C, int base, int v) {
    const int n = bit_len(v + 1) - 1;
    float bits = float(n);
    for (int k = 0; k < n; ++k) bits += c_bit(C, base + (k < 14 ? k : 14), 1);
    return bits + c_bit(C, base + (n < 14 ? n : 14), 0);
}

inline float c_sint(const float* C, int base, int v) {
    float bits = c_bit(C, base, v != 0 ? 1 : 0);
    if (v) bits += c_bit(C, base + 1, v < 0 ? 1 : 0) + c_uint(C, base + 2, std::abs(v) - 1);
    return bits;
}

inline void mpm_fill(int A, int B, int mpm[3]) {
    if (A == B) {
        if (A >= 3) {
            mpm[0] = A;
            auto mod33 = [](int v) { int r = v % 33; return r < 0 ? r + 33 : r; };
            mpm[1] = 3 + mod33(A - 4);
            mpm[2] = 3 + mod33(A - 2);
        } else {
            mpm[0] = A;
            int idx = 1;
            const int cand[4] = {0, 1, V_IDX, 2};
            for (int v : cand) {
                if (v != A) {
                    mpm[idx++] = v;
                    if (idx == 3) break;
                }
            }
        }
    } else {
        mpm[0] = A; mpm[1] = B;
        const int cand[3] = {1, 0, V_IDX};
        for (int v : cand) {
            if (v != A && v != B) { mpm[2] = v; break; }
        }
    }
}

inline void e_mode(EncState& st, Prob* P,
                   int pid, int m, const int mpm[3]) {
    int j = -1;
    for (int t = 0; t < 3; ++t) if (mpm[t] == m) { j = t; break; }
    if (j >= 0) {
        st.bit(P, O_MPM + pid, 1);
        st.bit(P, O_MI0 + pid, j > 0 ? 1 : 0);
        if (j > 0) st.bit(P, O_MI1 + pid, j > 1 ? 1 : 0);
        return;
    }
    st.bit(P, O_MPM + pid, 0);
    int r = m - (mpm[0] < m ? 1 : 0) - (mpm[1] < m ? 1 : 0) - (mpm[2] < m ? 1 : 0);
    int v = r < 31 ? r : (r + 31) >> 1;
    for (int b = 4; b >= 0; --b) st.bit(P, O_RM + pid * 5 + b, (v >> b) & 1);
    if (r >= 31) st.bit(P, O_RMX + pid, (r + 31) & 1);
}

// Cost of the 33 modes outside the list of likely modes, by their rank
inline void rank_costs(const float* C, int pid, float rk[NINTRA - 3]) {
    for (int r = 0; r < NINTRA - 3; ++r) {
        const int v = r < 31 ? r : (r + 31) >> 1;
        float bits = c_bit(C, O_MPM + pid, 0);
        for (int b = 4; b >= 0; --b) bits += c_bit(C, O_RM + pid * 5 + b, (v >> b) & 1);
        if (r >= 31) bits += c_bit(C, O_RMX + pid, (r + 31) & 1);
        rk[r] = bits;
    }
}

inline void mode_costs(const float* C, int pid, const int mpm[3], const float* rk, float out[NINTRA]) {
    for (int m = 0, r = 0; m < NINTRA; ++m)
        out[m] = m == mpm[0] || m == mpm[1] || m == mpm[2] ? 0.0f : rk[r++];
    const float hit = c_bit(C, O_MPM + pid, 1), rest = hit + c_bit(C, O_MI0 + pid, 1);
    out[mpm[0]] = hit + c_bit(C, O_MI0 + pid, 0);
    out[mpm[1]] = rest + c_bit(C, O_MI1 + pid, 0);
    out[mpm[2]] = rest + c_bit(C, O_MI1 + pid, 1);
}

inline int d_mode(DecState& ds, Prob* P,
                  int pid, const int mpm[3]) {
    if (ds.bit(P, O_MPM + pid)) {
        if (!ds.bit(P, O_MI0 + pid)) return mpm[0];
        return ds.bit(P, O_MI1 + pid) ? mpm[2] : mpm[1];
    }
    int v = 0;
    for (int b = 4; b >= 0; --b) v = (v << 1) | ds.bit(P, O_RM + pid * 5 + b);
    int r = (v < 31) ? v : (((v << 1) | ds.bit(P, O_RMX + pid)) - 31);
    int cnt = 0;
    for (int m = 0; m < NINTRA; ++m) {
        if (m != mpm[0] && m != mpm[1] && m != mpm[2]) {
            if (cnt == r) return m;
            ++cnt;
        }
    }
    return 0;
}

inline int mclass(int m) {
    if (m < 3) return m;
    if (m < NINTRA) return m <= 18 ? 3 : 4;
    return 5;
}

inline void e_tx(EncState& st, Prob* P, int pid, int si, int m, int tx) {
    int base = O_TX + ((pid * 5 + si) * 6 + mclass(m)) * 3;
    st.bit(P, base, tx != 0 ? 1 : 0);
    if (tx) {
        st.bit(P, base + 1, tx == 3 ? 1 : 0);
        if (tx != 3) st.bit(P, base + 2, tx == 2 ? 1 : 0);
    }
}

inline float c_tx(const float* C, int pid, int si, int m, int tx) {
    const int base = O_TX + ((pid * 5 + si) * 6 + mclass(m)) * 3;
    if (!tx) return c_bit(C, base, 0);
    const float bits = c_bit(C, base, 1) + c_bit(C, base + 1, tx == 3 ? 1 : 0);
    return tx == 3 ? bits : bits + c_bit(C, base + 2, tx == 2 ? 1 : 0);
}

inline int d_tx(DecState& ds, Prob* P, int pid, int si, int m) {
    int base = O_TX + ((pid * 5 + si) * 6 + mclass(m)) * 3;
    if (!ds.bit(P, base)) return 0;
    if (ds.bit(P, base + 1)) return 3;
    return ds.bit(P, base + 2) ? 2 : 1;
}

// Coefficient coding (e_coefs, c_coefs and d_coefs mirror each other).
// The context array A holds min(level, 3) in the low and min(level, 31) in the high byte of the five
// neighbours that are already coded. It is all zero between two calls.
inline int nb_sum(const uint16_t* a) { return a[1] + a[2] + a[CTX_STRIDE] + a[CTX_STRIDE + 1] + a[2 * CTX_STRIDE]; }
inline uint16_t nb_value(int level) { return uint16_t((level < 3 ? level : 3) | ((level < 31 ? level : 31) << 8)); }

struct CoefCtx {
    int sig, g1, g2, rem;
    explicit CoefCtx(int kt) : sig(O_SIG + kt * 36), g1(O_G1 + kt * 48), g2(O_G2 + kt * 24), rem(O_REM + kt * 270) {}
    int c_sig(int pc, int s) const { const int v = (s + 1) >> 1; return sig + pc * 6 + (v < 5 ? v : 5); }
    int c_g1(int pc, int s) const { return g1 + pc * 8 + (s < 7 ? s : 7); }
    int c_g2(int pc, int s) const { return g2 + (pc < 3 ? pc : 3) * 6 + ((s < 10 ? s : 10) >> 1); }
    int c_rem(int pc, int s2) const { const int b = bit_len(s2); return rem + ((pc < 2 ? pc : 2) * 6 + (b < 5 ? b : 5)) * 15; }
};

// Calls bit(context, value) for every bit of the last scan position L >= 0.
template <class F>
inline void last_bits(int L, int scan_id, int kt, F bit) {
    const int c = bit_len(L), base = O_LC + kt * 13;
    for (int i = 0; i < c; ++i) bit(base + i, 1);
    if (c < tbl().MAXC[scan_id]) bit(base + c, 0);
    int pre = 1;
    for (int k = c - 2; k >= 0; --k) {
        const int b = (L >> k) & 1;
        bit(c - 2 - k < 3 ? O_LB + (kt * 13 + c) * 8 + pre : O_LBK + (kt * 13 + c) * 12 + k, b);
        pre = (pre << 1) | b;
    }
}

inline int e_coefs(EncState& st, Prob* P, const int32_t* q, int qstride, int scan_id, int pid, int si,
                   int L, int prev_cbf, uint16_t* A) {
    const int kt = pid * 5 + si;
    st.bit(P, O_CBF + kt * 2 + prev_cbf, L >= 0 ? 1 : 0);
    if (L < 0) return 0;
    last_bits(L, scan_id, kt, [&](int i, int b) { st.bit(P, i, b); });
    const CoefCtx X(kt);
    const ScanPos* sc = tbl().SCAN[scan_id].data();
    for (int k = L; k >= 0; --k) {
        const ScanPos& z = sc[k];
        const int nb = nb_sum(A + z.cpos), s = nb & 255, v = q[z.r * qstride + z.c];
        if (k != L) st.bit(P, X.c_sig(z.pc, s), v != 0 ? 1 : 0);
        if (v == 0) continue;
        const int a = v < 0 ? -v : v;
        st.bit(P, X.c_g1(z.pc, s), a > 1 ? 1 : 0);
        if (a > 1) {
            st.bit(P, X.c_g2(z.pc, s), a > 2 ? 1 : 0);
            if (a > 2) st.e_uint(P, X.c_rem(z.pc, nb >> 8), a - 3);
        }
        if (k == 0) st.bit(P, O_DCS + pid, v < 0 ? 1 : 0);
        else st.bypass(v < 0 ? 1 : 0);
        A[z.cpos] = nb_value(a);
    }
    for (int k = L; k >= 0; --k) A[sc[k].cpos] = 0;
    return 1;
}

// Cost of a block in bits; gives up and returns more than max_bits as soon as that is certain.
inline float c_coefs(const float* C, const int32_t* q, int scan_id, int pid, int si,
                     int L, int prev_cbf, uint16_t* A, float max_bits = 1e30f) {
    const int kt = pid * 5 + si;
    float bits = c_bit(C, O_CBF + kt * 2 + prev_cbf, L >= 0 ? 1 : 0);
    if (L < 0) return bits;
    last_bits(L, scan_id, kt, [&](int i, int b) { bits += c_bit(C, i, b); });
    if (bits >= max_bits) return bits + 1.0f;
    const CoefCtx X(kt);
    const ScanPos* sc = tbl().SCAN[scan_id].data();
    int k = L;
    for (; k >= 0; --k) {
        const ScanPos& z = sc[k];
        const int nb = nb_sum(A + z.cpos), s = nb & 255, v = q[z.pos];
        if (k != L) bits += c_bit(C, X.c_sig(z.pc, s), v != 0 ? 1 : 0);
        if (v == 0) continue;
        const int a = v < 0 ? -v : v;
        bits += c_bit(C, X.c_g1(z.pc, s), a > 1 ? 1 : 0);
        if (a > 1) {
            bits += c_bit(C, X.c_g2(z.pc, s), a > 2 ? 1 : 0);
            if (a > 2) bits += c_uint(C, X.c_rem(z.pc, nb >> 8), a - 3);
        }
        bits += k == 0 ? c_bit(C, O_DCS + pid, v < 0 ? 1 : 0) : 1.0f;
        A[z.cpos] = nb_value(a);
        if (bits >= max_bits) { bits += 1.0f; break; }
    }
    for (int j = L; j >= std::max(k, 0); --j) A[sc[j].cpos] = 0;
    return bits;
}

// Writes the dequantized coefficients to c, which must be all zero, and their extent to nr x nc.
// Returns whether there are any.
inline bool d_coefs(DecState& ds, Prob* P, float* c, const float* step, float q_scale, int scan_id, int pid, int si,
                    int prev_cbf, uint16_t* A, int& nr, int& nc) {
    const int kt = pid * 5 + si;
    if (!ds.bit(P, O_CBF + kt * 2 + prev_cbf)) return false;
    const int maxc = tbl().MAXC[scan_id], lc = O_LC + kt * 13;
    int n = 0;
    while (n < maxc && ds.bit(P, lc + n)) ++n;
    int L = n > 0 ? 1 : 0;
    for (int k = n - 2; k >= 0; --k)
        L = (L << 1) | ds.bit(P, n - 2 - k < 3 ? O_LB + (kt * 13 + n) * 8 + L : O_LBK + (kt * 13 + n) * 12 + k);
    const CoefCtx X(kt);
    const ScanPos* sc = tbl().SCAN[scan_id].data();
    int mr = 0, mc = 0;
    for (int k = L; k >= 0; --k) {
        const ScanPos& z = sc[k];
        const int nb = nb_sum(A + z.cpos), s = nb & 255;
        if (k != L && !ds.bit(P, X.c_sig(z.pc, s))) continue;
        int a = 1;
        if (ds.bit(P, X.c_g1(z.pc, s))) {
            a = 2;
            if (ds.bit(P, X.c_g2(z.pc, s))) a = 3 + ds.d_uint(P, X.c_rem(z.pc, nb >> 8));
        }
        const int neg = k == 0 ? ds.bit(P, O_DCS + pid) : ds.bypass();
        c[z.pos] = float(neg ? -a : a) * (step[z.pos] * q_scale);
        A[z.cpos] = nb_value(a);
        mr = std::max<int>(mr, z.r); mc = std::max<int>(mc, z.c);
    }
    nr = mr + 1; nc = mc + 1;
    for (int r = 0; r < nr; ++r) std::memset(A + r * CTX_STRIDE, 0, size_t(nc) * sizeof(uint16_t));
    return true;
}

} // namespace codec6
