#pragma once
// Colour transforms of the lossless photo models.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

namespace codec_ll {

constexpr int NUM_RCT = 12;
constexpr int RCT_JPEG = 11; // the YCbCr values of a picture that was once a JPEG file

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

// The colour conversion of JPEG decoders (T.871, 16-bit constants, rounded as in libjpeg).
// A JPEG file only ever gives colours that this function can produce, about a quarter of all.
// So such a picture is coded as Y, Cb - 128, Cr - 128. Colours that do not fit are listed apart.
inline int clip8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
inline void jpeg_to_rgb(int y, int cb, int cr, int& R, int& G, int& B) {
    R = clip8(y + ((91881 * cr + 32768) >> 16));
    G = clip8(y + ((-22554 * cb - 46802 * cr + 32768) >> 16));
    B = clip8(y + ((116130 * cb + 32768) >> 16));
}

// Finds values with jpeg_to_rgb(c) == rgb, near the values p expected here. Returns false if there are none.
inline bool rgb_to_jpeg(int R, int G, int B, const int16_t* p, int16_t* c) {
    const auto fits = [&](int y, int cb, int cr) {
        int r, g, b;
        jpeg_to_rgb(y, cb, cr, r, g, b);
        return r == R && g == G && b == B;
    };
    const int y = (19595 * R + 38470 * G + 7471 * B + 32768) >> 16;
    const int u = std::min(127, (-11059 * R - 21709 * G + 32768 * B + 32767) >> 16);
    const int v = std::min(127, (32768 * R - 27439 * G - 5329 * B + 32767) >> 16);
    const auto set = [&](int a, int b, int d) { c[0] = int16_t(a); c[1] = int16_t(b); c[2] = int16_t(d); };
    const auto lo = std::min({R, G, B}), hi = std::max({R, G, B});
    if (lo == 0 || hi == 255) {
        // A limited channel leaves a choice: take the values closest to p.
        if (fits(p[0], p[1], p[2])) {
            set(p[0], p[1], p[2]);
            return true;
        }
        int best = 1 << 30;
        const auto offer = [&](int a, int b, int d) {
            const int cost = std::abs(a - p[0]) + 2 * (std::abs(b - p[1]) + std::abs(d - p[2]));
            if (cost >= best || a < 0 || a > 255 || b < -128 || b > 127 || d < -128 || d > 127 || !fits(a, b, d)) return;
            best = cost;
            set(a, b, d);
        };
        constexpr int8_t NEAR[7] = {0, -1, 1, -2, 2, -3, 3};
        for (const auto& o : {std::pair<int, int>{p[1], p[2]}, {u, v}})
            for (const int i : NEAR)
                for (const int k : NEAR) {
                    const int b = o.first + i, d = o.second + k;
                    if (2 * (std::abs(b - p[1]) + std::abs(d - p[2])) >= best) continue;
                    offer(p[0], b, d);
                    offer(R - ((91881 * d + 32768) >> 16), b, d);
                    offer(G - ((-22554 * b - 46802 * d + 32768) >> 16), b, d);
                    offer(B - ((116130 * b + 32768) >> 16), b, d);
                }
        if (best < 1 << 30) return true;
    }
    // Each Cr gives one Y (from R), and that gives one Cb (from B).
    for (const int d : {v, v - 1, v + 1}) {
        const int a = R - ((91881 * d + 32768) >> 16), b = ((B - a) * 36984 + 32768) >> 16;
        if (a >= 0 && a <= 255 && b >= -128 && b <= 127 && d >= -128 && d <= 127 && fits(a, b, d)) {
            set(a, b, d);
            return true;
        }
    }
    set(y, u, v);
    return false;
}

} // namespace codec_ll
