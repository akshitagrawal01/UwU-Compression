#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>
#include "codec6_dct_data.hpp"

namespace codec6 {

constexpr uint8_t MAGIC_V6[4] = {'V', '6', 'F', '4'};
constexpr uint32_t MAX_DIM_V6 = 65535;
constexpr uint64_t MAX_PIXELS_V6 = 134217728ULL;

constexpr int SIZES[5] = {64, 32, 16, 8, 4};
constexpr int NINTRA = 36;
constexpr int CFL = 38;
constexpr int PAL_MODE = 39;
constexpr int IBC_MODE = 40;
constexpr int V_IDX = 27;
constexpr int TXMAX = 16;         // largest side with DST-VII
constexpr int IBC_REACH = 48;     // block copy reads at most this many rows above the block
constexpr int BAND_ROWS = 4;      // CTU rows per independent band when TOOL_WPP is off

constexpr int RECT_H[6] = {32, 16, 16, 8, 8, 4};
constexpr int RECT_W[6] = {16, 32, 8, 16, 4, 8};

constexpr int ANG[33] = {
    32, 26, 21, 17, 13, 9, 5, 2, 0, -2, -5, -9, -13, -17, -21, -26,
    -32, -26, -21, -17, -13, -9, -5, -2, 0, 2, 5, 9, 13, 17, 21, 26, 32
};

constexpr int THR_ARR[5] = {0, 0, 1, 7, 99};  // smallest angle difference with smoothed references
constexpr int CDEF_DY[8] = {0, 1, 1, 2, 1, 2, 1, 1};
constexpr int CDEF_DX[8] = {1, 2, 1, 1, 0, -1, -1, -2};

constexpr float FWD_BT601[3][3] = {
    {0.299f, 0.587f, 0.114f},
    {-0.168735892f, -0.331264108f, 0.5f},
    {0.5f, -0.418687589f, -0.081312411f}
};

// Inverse of FWD_BT601
constexpr float INV_BT601[3][3] = {
    {1.0f, 4.697822699997727e-10f, 1.4020000001585384f},
    {1.0f, -0.3441362864820193f, -0.714136286538222f},
    {1.0f, 1.7720000002147411f, 1.3204690999481352e-09f}
};

// Context offsets
constexpr int O_SPLIT   = 0;
constexpr int O_SP      = O_SPLIT + 12;
constexpr int O_MPM     = O_SP + 15;
constexpr int O_MI0     = O_MPM + 3;
constexpr int O_MI1     = O_MI0 + 3;
constexpr int O_RM      = O_MI1 + 3;
constexpr int O_RMX     = O_RM + 15;
constexpr int O_CFA     = O_RMX + 3;
constexpr int O_TX      = O_CFA + 51;
constexpr int O_CBF     = O_TX + 270;
constexpr int O_LC      = O_CBF + 30;
constexpr int O_LB      = O_LC + 195;
constexpr int O_LBK     = O_LB + 1560;
constexpr int O_DCS     = O_LBK + 2340;
constexpr int O_SIG     = O_DCS + 3;
constexpr int O_G1      = O_SIG + 540;
constexpr int O_G2      = O_G1 + 720;
constexpr int O_REM     = O_G2 + 360;
constexpr int O_BT      = O_REM + 4050;
constexpr int O_BTD     = O_BT + 12;
constexpr int O_SCC     = O_BTD + 12;
constexpr int O_SCC_T   = O_SCC + 15;
constexpr int O_IBC_DY  = O_SCC_T + 15;
constexpr int O_IBC_DX  = O_IBC_DY + 60;
constexpr int O_PAL_K   = O_IBC_DX + 60;
constexpr int O_PAL_V   = O_PAL_K + 9;
constexpr int O_PAL_EQ  = O_PAL_V + 102;
constexpr int O_PAL_IDX = O_PAL_EQ + 12;
constexpr int NCTX      = O_PAL_IDX + 12;

// log2 and 2^x from basic IEEE operations only: C libraries differ in the last bits of theirs, and the encoder
// must make the same choices everywhere.
inline double fixed_log2(double x) {  // x > 0 and normal
    const uint64_t u = std::bit_cast<uint64_t>(x);
    int e = int(u >> 52) - 1023;
    double m = std::bit_cast<double>((u & 0xFFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL);
    if (m > 1.4142135623730951) { m *= 0.5; ++e; }
    const double t = (m - 1.0) / (m + 1.0), t2 = t * t;
    double s = 0.0;
    for (int k = 23; k >= 1; k -= 2) s = s * t2 + 1.0 / k;
    return e + 2.8853900817779268 * t * s;  // 2 / ln 2
}

inline double fixed_exp2(double x) {  // |x| < 1000
    const double n = std::floor(x), f = (x - n) * 0.69314718055994531;
    double s = 1.0;
    for (int k = 17; k >= 1; --k) s = 1.0 + s * f / k;
    return s * std::bit_cast<double>(uint64_t(int64_t(n) + 1023) << 52);
}

inline int bit_len(int64_t v) { return v > 0 ? int(std::bit_width(uint64_t(v))) : 0; }

// One step of a coefficient scan: position in the block, in the context array, and the position class.
struct ScanPos { uint16_t pos, cpos; uint8_t r, c, pc; };
constexpr int CTX_STRIDE = 66;  // context array: 64 plus the two neighbours to the right

struct Tables {
    int INV_ARR[33]{};
    float LVL_LUT[512]{};
    float BITS[4097]{};              // -log2(i / 4096)

    // Transform matrices by log2 size: basis vectors in rows (M) and in columns (T)
    std::vector<float> DCT_M[7], DCT_T[7], DST_M[7], DST_T[7];

    std::vector<ScanPos> SCAN[11];
    std::vector<uint16_t> SCAN_POS[11];  // the inverse: place in the scan by position
    int MAXC[11]{};

    std::vector<int> ALF_DY2, ALF_DX2;
    std::vector<int> ALF_DY3, ALF_DX3;

    Tables() {
        INV_ARR[2] = 4096; INV_ARR[5] = 1638; INV_ARR[9] = 910; INV_ARR[13] = 630;
        INV_ARR[17] = 482; INV_ARR[21] = 390; INV_ARR[26] = 315; INV_ARR[32] = 256;

        BITS[0] = 30.0f;
        for (int i = 1; i <= 4096; ++i) BITS[i] = float(-fixed_log2(double(i) / 4096.0));
        LVL_LUT[0] = 0.5f; LVL_LUT[1] = 3.0f; LVL_LUT[2] = 4.5f;
        for (int i = 3; i < 512; ++i) LVL_LUT[i] = float(5.0 + 2.0 * fixed_log2(double(i - 1)));

        auto fill = [](std::vector<float>& M, std::vector<float>& T, const uint64_t* bits, int N) {
            M.resize(size_t(N) * N); T.resize(size_t(N) * N);
            for (int r = 0; r < N; ++r)
                for (int c = 0; c < N; ++c) M[r * N + c] = T[c * N + r] = float(std::bit_cast<double>(bits[r * N + c]));
        };
        fill(DCT_M[6], DCT_T[6], DCT64_BITS, 64);
        fill(DCT_M[5], DCT_T[5], DCT32_BITS, 32);
        fill(DCT_M[4], DCT_T[4], DCT16_BITS, 16);
        fill(DCT_M[3], DCT_T[3], DCT8_BITS, 8);
        fill(DCT_M[2], DCT_T[2], DCT4_BITS, 4);
        fill(DST_M[4], DST_T[4], DST16_BITS, 16);
        fill(DST_M[3], DST_T[3], DST8_BITS, 8);
        fill(DST_M[2], DST_T[2], DST4_BITS, 4);

        // Diagonal scans, alternating in direction
        for (int si = 0; si < 11; ++si) {
            const int Hb = si < 5 ? SIZES[si] : RECT_H[si - 5], Wb = si < 5 ? SIZES[si] : RECT_W[si - 5];
            for (int d = 0; d <= Hb + Wb - 2; ++d)
                for (int i = 0; i <= d; ++i) {
                    const int r = (d & 1) ? i : d - i, c = d - r;
                    if (r >= Hb || c >= Wb) continue;
                    const int pc = d == 0 ? 0 : d < 2 ? 1 : d < 4 ? 2 : d < 7 ? 3 : d < 12 ? 4 : 5;
                    SCAN[si].push_back({uint16_t(r * Wb + c), uint16_t(r * CTX_STRIDE + c), uint8_t(r), uint8_t(c), uint8_t(pc)});
                }
            SCAN_POS[si].resize(SCAN[si].size());
            for (size_t k = 0; k < SCAN[si].size(); ++k) SCAN_POS[si][SCAN[si][k].pos] = uint16_t(k);
            MAXC[si] = bit_len(Hb * Wb - 1);
        }

        auto fill_alf = [](int rad, std::vector<int>& dys, std::vector<int>& dxs) {
            for (int dy = 0; dy <= rad; ++dy) {
                for (int dx = -rad; dx <= rad; ++dx) {
                    if (std::abs(dy) + std::abs(dx) > rad || (dy == 0 && dx <= 0)) continue;
                    dys.push_back(dy);
                    dxs.push_back(dx);
                }
            }
        };
        fill_alf(2, ALF_DY2, ALF_DX2);
        fill_alf(3, ALF_DY3, ALF_DX3);
    }
};

inline const Tables& tbl() {
    static const std::unique_ptr<const Tables> T = std::make_unique<Tables>();
    return *T;
}

} // namespace codec6
