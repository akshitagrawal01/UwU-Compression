// Lossless coding of screenshots, drawings and other images with few colours or many repeats:
// an LZ search with adaptive binary contexts. Three layouts (body byte 2): 0 two colours, 1 up to
// 4096 colours, 2 true colour.
#include "codec_ll_screen.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace codec_ll::screen {
namespace {

// ---------------------------------------------------------------- binary range coder
struct EncState {
    uint64_t low = 0;
    uint64_t range = 0xFFFFFFFFULL;
    uint64_t cache = 0;
    uint64_t csize = 1;
    std::vector<uint8_t> out;

    explicit EncState(size_t reserve_bytes = 4096) { out.reserve(reserve_bytes); }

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
        while (__builtin_expect(range < 0x1000000ULL, 0)) {
            range = (range << 8) & 0xFFFFFFFFULL;
            shift();
        }
    }

    inline void bit(int32_t* p1a, int32_t* p2a, int i, int b) {
        int32_t p1 = p1a[i], p2 = p2a[i];
        int64_t p = (p1 + p2) >> 1;
        p = p < 64 ? 64 : (p > 32704 ? 32704 : p);
        uint64_t bound = (range >> 15) * static_cast<uint64_t>(p);
        if (b) {
            low += bound;
            range -= bound;
            p1a[i] = p1 - (p1 >> 4);
            p2a[i] = p2 - (p2 >> 7);
        } else {
            range = bound;
            p1a[i] = p1 + ((32768 - p1) >> 4);
            p2a[i] = p2 + ((32768 - p2) >> 7);
        }
        norm();
    }

    inline void bit_sharp(int32_t* p1a, int32_t* p2a, int i, int b) {
        int32_t p1 = p1a[i], p2 = p2a[i];
        int64_t p = (p1 + p2) >> 1;
        p = p < 8 ? 8 : (p > 32760 ? 32760 : p);
        uint64_t bound = (range >> 15) * static_cast<uint64_t>(p);
        if (b) {
            low += bound;
            range -= bound;
            p1a[i] = p1 - (p1 >> 5);
            p2a[i] = p2 - (p2 >> 8);
        } else {
            range = bound;
            p1a[i] = p1 + ((32768 - p1) >> 5);
            p2a[i] = p2 + ((32768 - p2) >> 8);
        }
        norm();
    }

    inline void bypass(int b) {
        uint64_t bound = range >> 1;
        if (b) {
            low += bound;
            range -= bound;
        } else {
            range = bound;
        }
        norm();
    }

    void finish() {
        for (int k = 0; k < 5; ++k) shift();
    }
};

struct DecState {
    uint32_t code_val = 0;
    uint32_t range = 0xFFFFFFFFU;
    const uint8_t* start = nullptr;
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    size_t eof_reads = 0;
    bool corrupt = false;

    DecState(const uint8_t* d, size_t n) : start(d), ptr(d), end(d + n) {
        for (int k = 0; k < 5; ++k) code_val = (code_val << 8) | rd();
    }

    inline uint32_t rd() {
        if (__builtin_expect(ptr < end, 1)) return *ptr++;
        if (__builtin_expect(++eof_reads > 16, 0)) corrupt = true;
        return 0;
    }

    inline void norm() {
        if (__builtin_expect(range < 0x1000000U, 0)) {
            if (__builtin_expect(ptr + 4 <= end, 1)) {
                const uint32_t nb = static_cast<uint32_t>(__builtin_clz(range | 1u)) >> 3;
                const uint32_t sh = nb << 3;
                uint32_t raw;
                std::memcpy(&raw, ptr, 4);
                raw = __builtin_bswap32(raw);
                code_val = static_cast<uint32_t>((uint64_t(code_val) << sh) | (uint64_t(raw) >> (32 - sh)));
                range <<= sh;
                ptr += nb;
            } else {
                do {
                    range <<= 8;
                    code_val = (code_val << 8) | rd();
                } while (range < 0x1000000U);
            }
        }
    }

    inline int bit(int32_t* p1a, int32_t* p2a, int i) {
        int32_t p1 = p1a[i], p2 = p2a[i];
        int32_t p = (p1 + p2) >> 1;
        p = p < 64 ? 64 : (p > 32704 ? 32704 : p);
        uint32_t bound = (range >> 15) * static_cast<uint32_t>(p);
        int b = (code_val >= bound) ? 1 : 0;
        if (!b) {
            range = bound;
            p1a[i] = p1 + ((32768 - p1) >> 4);
            p2a[i] = p2 + ((32768 - p2) >> 7);
        } else {
            code_val -= bound;
            range -= bound;
            p1a[i] = p1 - (p1 >> 4);
            p2a[i] = p2 - (p2 >> 7);
        }
        norm();
        return b;
    }

    inline int bit_sharp(int32_t* p1a, int32_t* p2a, int i) {
        int32_t p1 = p1a[i], p2 = p2a[i];
        int32_t p = (p1 + p2) >> 1;
        p = p < 8 ? 8 : (p > 32760 ? 32760 : p);
        uint32_t bound = (range >> 15) * static_cast<uint32_t>(p);
        int b = (code_val >= bound) ? 1 : 0;
        if (!b) {
            range = bound;
            p1a[i] = p1 + ((32768 - p1) >> 5);
            p2a[i] = p2 + ((32768 - p2) >> 8);
        } else {
            code_val -= bound;
            range -= bound;
            p1a[i] = p1 - (p1 >> 5);
            p2a[i] = p2 - (p2 >> 8);
        }
        norm();
        return b;
    }

    inline int bypass() {
        uint32_t bound = range >> 1;
        int b = (code_val >= bound) ? 1 : 0;
        code_val -= b ? bound : 0;
        range = b ? (range - bound) : bound;
        norm();
        return b;
    }
};


inline void put_u_ctx(EncState& st, int32_t* p1, int32_t* p2, int base, int cap, uint32_t val_p1) {
    int n = 0;
    while (n < 30 && (val_p1 >> (n + 1)) > 0) ++n;
    for (int k = 0; k < n; ++k) st.bit(p1, p2, base + std::min(k, cap), 1);
    st.bit(p1, p2, base + std::min(n, cap), 0);
    if (n >= 1) {
        st.bit(p1, p2, base + cap + 1 + std::min(n - 1, 5), int((val_p1 >> (n - 1)) & 1));
        for (int k = n - 2; k >= 0; --k) st.bypass(int((val_p1 >> k) & 1));
    }
}

inline uint32_t get_u_ctx(DecState& ds, int32_t* p1, int32_t* p2, int base, int cap, int max_n, int& merr) {
    int n = 0;
    while (ds.bit(p1, p2, base + std::min(n, cap))) {
        ++n;
        if (n > max_n) { merr = 1; return 0; }
    }
    uint32_t v = 1;
    if (n >= 1) {
        v = (v << 1) | uint32_t(ds.bit(p1, p2, base + cap + 1 + std::min(n - 1, 5)));
        for (int k = n - 2; k >= 0; --k) v = (v << 1) | uint32_t(ds.bypass());
    }
    return v;
}

inline void put_vli(EncState& st, int32_t* p1, int32_t* p2, int base, int max_k, uint32_t val) {
    int n = 0;
    if (val > 0) n = 1 + (31 - __builtin_clz(val));
    for (int k = 0; k < n; ++k) st.bit(p1, p2, base + std::min(k, max_k), 1);
    st.bit(p1, p2, base + std::min(n, max_k), 0);
    if (n >= 2) {
        st.bit(p1, p2, base + max_k + 1 + std::min(n - 2, 10), int((val >> (n - 2)) & 1));
        for (int k = n - 3; k >= 0; --k) st.bypass(int((val >> k) & 1));
    }
}

inline uint32_t get_vli(DecState& ds, int32_t* p1, int32_t* p2, int base, int max_k, int max_n, int& merr) {
    int n = 0;
    while (ds.bit(p1, p2, base + std::min(n, max_k))) {
        ++n;
        if (n > max_n) { merr = 1; return 0; }
    }
    if (n == 0) return 0;
    if (n == 1) return 1;
    uint32_t v = 1;
    v = (v << 1) | uint32_t(ds.bit(p1, p2, base + max_k + 1 + std::min(n - 2, 10)));
    for (int k = n - 3; k >= 0; --k) v = (v << 1) | uint32_t(ds.bypass());
    return v;
}

inline void put_tree(EncState& st, int32_t* p1, int32_t* p2, int base, int bits, uint32_t v) {
    int node = 1;
    for (int b = bits - 1; b >= 0; --b) {
        int bit = int((v >> b) & 1);
        st.bit(p1, p2, base + node, bit);
        node = (node << 1) | bit;
    }
}

inline uint32_t get_tree(DecState& ds, int32_t* p1, int32_t* p2, int base, int bits) {
    int node = 1;
    for (int b = bits - 1; b >= 0; --b) {
        node = (node << 1) | ds.bit(p1, p2, base + node);
    }
    return uint32_t(node - (1 << bits));
}

inline void dcache_push_n(uint32_t* dc, int N, uint32_t d) {
    if (!d) return;
    int pos = -1;
    for (int k = 0; k < N; ++k) if (dc[k] == d) { pos = k; break; }
    if (pos == 0) return;
    int end = pos > 0 ? pos : (N - 1);
    for (int k = end; k > 0; --k) dc[k] = dc[k - 1];
    dc[0] = d;
}

// log2(v) for v >= 1, at most 0.01 off. std::log2 differs between maths libraries, and the search
// must make the same choices everywhere.
inline double log2_about(uint32_t v) {
    const int e = 31 - __builtin_clz(v);
    const double f = double(v) / double(1u << e) - 1.0;
    return e + f * (1.3431 - 0.3431 * f);
}

inline int pal_med(int w, int n, int nw) {
    int mn = w < n ? w : n;
    int mx = w > n ? w : n;
    return (nw >= mx) ? mn : ((nw <= mn) ? mx : (w + n - nw));
}

inline void enc_pal_rgb(EncState& st, const uint32_t* spal, int npal) {
    std::vector<int32_t> p1(1024, 16384), p2(1024, 16384);
    int pr = 0, pg = 0, pb = 0;
    for (int k = 0; k < npal; ++k) {
        int r = int((spal[k] >> 16) & 255);
        int g = int((spal[k] >> 8) & 255);
        int b = int(spal[k] & 255);
        int d[3] = {g - pg, (r - pr) - (g - pg), (b - pb) - (g - pg)};
        for (int c = 0; c < 3; ++c) {
            int v = d[c], base = c * 64;
            if (!v) st.bit(p1.data(), p2.data(), base, 0);
            else {
                st.bit(p1.data(), p2.data(), base, 1);
                st.bit(p1.data(), p2.data(), base + 1, v < 0 ? 1 : 0);
                put_u_ctx(st, p1.data(), p2.data(), base + 2, 8, uint32_t(std::abs(v)));
            }
        }
        pr = r; pg = g; pb = b;
    }
}

inline int dec_pal_rgb(DecState& ds, uint32_t* pal, int npal) {
    std::vector<int32_t> p1(1024, 16384), p2(1024, 16384);
    int pr = 0, pg = 0, pb = 0;
    for (int k = 0; k < npal; ++k) {
        if (__builtin_expect(ds.corrupt, 0)) return 8;
        int d[3]{};
        for (int c = 0; c < 3; ++c) {
            int base = c * 64;
            if (ds.bit(p1.data(), p2.data(), base)) {
                bool neg = ds.bit(p1.data(), p2.data(), base + 1) != 0;
                int merr = 0;
                int mag = int(get_u_ctx(ds, p1.data(), p2.data(), base + 2, 8, 9, merr));
                if (merr || mag > 512) return 2;
                d[c] = neg ? -mag : mag;
            }
        }
        int g = pg + d[0];
        int r = pr + d[0] + d[1];
        int b = pb + d[0] + d[2];
        if (uint32_t(r) > 255u || uint32_t(g) > 255u || uint32_t(b) > 255u) return 3;
        pal[k] = (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        pr = r; pg = g; pb = b;
    }
    return 0;
}

// submode 0: Binary byte-packed 2D-LZ77
inline std::vector<uint8_t> enc_two(const uint8_t* bidx, int H, int W, uint32_t c0, uint32_t c1) {
    const int Wb = (W + 7) / 8;
    const size_t NB = size_t(H) * Wb;
    std::vector<uint8_t> buf(NB, 0);
    for (int y = 0; y < H; ++y) {
        uint8_t* dr = buf.data() + size_t(y) * Wb;
        const uint8_t* sr = bidx + size_t(y) * W;
        for (int x = 0; x < W; ++x) {
            if (sr[x]) dr[x >> 3] |= uint8_t(1u << (7 - (x & 7)));
        }
    }
    EncState rc(NB / 4 + 4096);
    constexpr int NP = 4096;
    std::vector<int32_t> p1(NP, 16384), p2(NP, 16384);
    std::vector<int32_t> lp1(256 * 256, 16384), lp2(256 * 256, 16384);

    constexpr int HTSZ = 65536, WAY = 8;
    std::vector<int32_t> ht2(HTSZ * WAY, -1);
    std::vector<int32_t> ht4(HTSZ * 4, -1);
    uint32_t dc[16];
    for (int k = 0; k < 16; ++k) dc[k] = uint32_t(k < 8 ? (k + 1) : (k - 7) * Wb);
    auto ml = [&](size_t ref, size_t pos, size_t lim) {
        size_t l = 0;
        while (l < lim && buf[ref + l] == buf[pos + l]) ++l;
        return l;
    };
    auto insert_h = [&](size_t p) {
        if (p + 2 <= NB) {
            uint32_t h = uint32_t(((uint32_t(buf[p]) | (uint32_t(buf[p + 1]) << 8)) * 2654435761U) >> 16);
            size_t base = size_t(h) * WAY;
            if (ht2[base] != int32_t(p)) {
                for (int w = WAY - 1; w > 0; --w) ht2[base + w] = ht2[base + w - 1];
                ht2[base] = int32_t(p);
            }
        }
        if (p + 4 <= NB) {
            uint32_t v; std::memcpy(&v, buf.data() + p, 4);
            uint32_t h = (v * 2654435761U) >> 16;
            size_t base = size_t(h) * 4;
            if (ht4[base] != int32_t(p)) {
                for (int w = 3; w > 0; --w) ht4[base + w] = ht4[base + w - 1];
                ht4[base] = int32_t(p);
            }
        }
    };
    auto find_best = [&](size_t i, size_t& blen, int& bkind, uint32_t& bdist, int& barg) {
        blen = 0; bkind = -1; bdist = 0; barg = 0;
        const size_t lim = std::min<size_t>(NB - i, 65535);
        uint32_t quick[6] = {1u, uint32_t(Wb), 2u, uint32_t(2 * Wb), uint32_t(Wb > 1 ? Wb - 1 : 0), uint32_t(Wb + 1)};
        for (int k = 0; k < 6; ++k) {
            uint32_t d = quick[k];
            if (!d || size_t(d) > i || buf[i] != buf[i - d]) continue;
            size_t l = ml(i - d, i, lim);
            if (l > blen + (k < 2 ? 0 : 1) || (l > blen && l >= 2)) {
                blen = l; bkind = (k < 2 ? k : 2); barg = k - 2; bdist = d;
            }
        }
        for (int k = 0; k < 16; ++k) {
            uint32_t d = dc[k];
            if (!d || size_t(d) > i || buf[i] != buf[i - d]) continue;
            size_t l = ml(i - d, i, lim);
            if (l >= 2 && l > blen) { blen = l; bkind = 3; barg = k; bdist = d; }
        }
        if (i + 4 <= NB) {
            uint32_t v; std::memcpy(&v, buf.data() + i, 4);
            uint32_t h = (v * 2654435761U) >> 16;
            size_t base = size_t(h) * 4;
            for (int w = 0; w < 4; ++w) {
                int32_t ref = ht4[base + w];
                if (ref < 0 || size_t(ref) >= i) continue;
                uint32_t d = uint32_t(i - size_t(ref));
                if (d >= (1u << 22)) continue;
                size_t l = ml(size_t(ref), i, lim);
                if (l >= 4 && l > blen + (bkind == 4 ? 0 : 1)) { blen = l; bkind = 4; bdist = d; }
            }
        }
        if (i + 2 <= NB && blen < 16) {
            uint32_t h = uint32_t(((uint32_t(buf[i]) | (uint32_t(buf[i + 1]) << 8)) * 2654435761U) >> 16);
            size_t base = size_t(h) * WAY;
            for (int w = 0; w < WAY; ++w) {
                int32_t ref = ht2[base + w];
                if (ref < 0 || size_t(ref) >= i) continue;
                uint32_t d = uint32_t(i - size_t(ref));
                if (d >= (1u << 22)) continue;
                if (buf[ref] != buf[i] || buf[ref + 1] != buf[i + 1]) continue;
                size_t l = ml(size_t(ref), i, lim);
                if (l >= (d < 512 ? 2u : 3u) && l >= blen + (bkind == 4 ? 0 : 2)) {
                    blen = l; bkind = 4; bdist = d;
                }
            }
        }
    };

    size_t i = 0;
    int prev_m = 0;
    while (i < NB) {
        size_t blen = 0; int bkind = -1, barg = 0; uint32_t bdist = 0;
        find_best(i, blen, bkind, bdist, barg);
        bool ok = (blen >= 2) || (blen == 1 && (bkind == 0 || bkind == 1));
        if (ok && blen >= 2 && blen < 16 && i + 1 < NB) {
            insert_h(i);
            size_t l2 = 0; int k2 = -1, a2 = 0; uint32_t d2 = 0;
            find_best(i + 1, l2, k2, d2, a2);
            if (l2 >= blen + 2) ok = false;
        }
        int mctx = (prev_m << 2) | ((i > 0 && buf[i - 1] == 0) ? 1 : 0) | ((i >= size_t(Wb) && buf[i - Wb] == 0) ? 2 : 0);
        if (ok) {
            rc.bit(p1.data(), p2.data(), mctx, 1);
            if (bkind == 0 || bkind == 1) {
                rc.bit(p1.data(), p2.data(), 16 + prev_m, 0);
                rc.bit(p1.data(), p2.data(), 24 + prev_m, bkind);
            } else {
                rc.bit(p1.data(), p2.data(), 16 + prev_m, 1);
                if (bkind == 3) {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 0);
                    put_tree(rc, p1.data(), p2.data(), 64, 4, uint32_t(barg));
                } else if (bkind == 2) {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 1);
                    rc.bit(p1.data(), p2.data(), 48, 0);
                    put_tree(rc, p1.data(), p2.data(), 100, 2, uint32_t(barg));
                } else {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 1);
                    rc.bit(p1.data(), p2.data(), 48, 1);
                    put_vli(rc, p1.data(), p2.data(), 128, 16, bdist - 1);
                }
            }
            if (bkind >= 2) dcache_push_n(dc, 16, bdist);
            int lc = (bkind < 2) ? bkind : (bkind == 3 ? 2 : 3);
            put_vli(rc, p1.data(), p2.data(), 256 + lc * 48, 12, uint32_t(blen - 1));
            for (size_t k = 0; k < blen; ++k) insert_h(i + k);
            prev_m = 1;
            i += blen;
        } else {
            rc.bit(p1.data(), p2.data(), mctx, 0);
            int prev_b = (i >= size_t(Wb)) ? buf[i - Wb] : (i > 0 ? buf[i - 1] : 0);
            uint8_t v = buf[i];
            int node = 1;
            int32_t* q1 = lp1.data() + size_t(prev_b) * 256;
            int32_t* q2 = lp2.data() + size_t(prev_b) * 256;
            for (int b = 7; b >= 0; --b) {
                int bit = (v >> b) & 1;
                rc.bit(q1, q2, node, bit);
                node = (node << 1) | bit;
            }
            insert_h(i);
            prev_m = 0;
            ++i;
        }
    }
    rc.finish();
    std::vector<uint8_t> out;
    out.reserve(9 + rc.out.size());
    out.push_back(1); out.push_back(0); out.push_back(0); // npal=2, submode=0
    out.push_back(uint8_t(c0 >> 16)); out.push_back(uint8_t(c0 >> 8)); out.push_back(uint8_t(c0));
    out.push_back(uint8_t(c1 >> 16)); out.push_back(uint8_t(c1 >> 8)); out.push_back(uint8_t(c1));
    out.insert(out.end(), rc.out.begin(), rc.out.end());
    return out;
}

inline int dec_two(const uint8_t* body, size_t blen, int H, int W, std::vector<uint8_t>& rgb) {
    if (blen < 9 + 5) return 3;
    const size_t HW = size_t(H) * W;
    uint32_t pal[2];
    for (int k = 0; k < 2; ++k) {
        pal[k] = (uint32_t(body[3 + k * 3]) << 16) | (uint32_t(body[4 + k * 3]) << 8) | uint32_t(body[5 + k * 3]);
    }
    const int Wb = (W + 7) / 8;
    const size_t NB = size_t(H) * Wb;
    std::vector<uint8_t> buf(NB, 0);
    DecState ds(body + 9, blen - 9);
    constexpr int NP = 4096;
    std::vector<int32_t> p1(NP, 16384), p2(NP, 16384);
    std::vector<int32_t> lp1(256 * 256, 16384), lp2(256 * 256, 16384);
    uint32_t quick[4] = {2u, uint32_t(2 * Wb), uint32_t(Wb > 1 ? Wb - 1 : 0), uint32_t(Wb + 1)};
    uint32_t dc[16];
    for (int k = 0; k < 16; ++k) dc[k] = uint32_t(k < 8 ? (k + 1) : (k - 7) * Wb);

    size_t i = 0;
    int prev_m = 0;
    while (i < NB) {
        if (__builtin_expect(ds.corrupt, 0)) return 8;
        int mctx = (prev_m << 2) | ((i > 0 && buf[i - 1] == 0) ? 1 : 0) | ((i >= size_t(Wb) && buf[i - Wb] == 0) ? 2 : 0);
        if (ds.bit(p1.data(), p2.data(), mctx)) {
            int merr = 0;
            int bkind = 0;
            uint32_t dist = 0;
            if (!ds.bit(p1.data(), p2.data(), 16 + prev_m)) {
                bkind = ds.bit(p1.data(), p2.data(), 24 + prev_m);
                dist = (bkind == 0) ? 1u : uint32_t(Wb);
            } else if (!ds.bit(p1.data(), p2.data(), 32 + prev_m)) {
                bkind = 3;
                uint32_t idx_d = get_tree(ds, p1.data(), p2.data(), 64, 4);
                if (idx_d >= 16) return 5;
                dist = dc[idx_d];
            } else if (!ds.bit(p1.data(), p2.data(), 48)) {
                bkind = 2;
                uint32_t idx_q = get_tree(ds, p1.data(), p2.data(), 100, 2);
                if (idx_q >= 4 || quick[idx_q] == 0) return 6;
                dist = quick[idx_q];
            } else {
                bkind = 4;
                uint32_t d0 = get_vli(ds, p1.data(), p2.data(), 128, 16, 23, merr);
                if (merr || d0 >= (1u << 22)) return 7;
                dist = d0 + 1;
            }
            if (bkind >= 2) dcache_push_n(dc, 16, dist);
            int lc = (bkind < 2) ? bkind : (bkind == 3 ? 2 : 3);
            uint32_t l0 = get_vli(ds, p1.data(), p2.data(), 256 + lc * 48, 12, 17, merr);
            if (merr || l0 >= 65535u) return 9;
            size_t len = size_t(l0) + 1;
            if (dist == 0 || size_t(dist) > i || i + len > NB) return 10;
            for (size_t k = 0; k < len; ++k) buf[i + k] = buf[i + k - dist];
            prev_m = 1;
            i += len;
        } else {
            int prev_b = (i >= size_t(Wb)) ? buf[i - Wb] : (i > 0 ? buf[i - 1] : 0);
            int node = 1;
            int32_t* q1 = lp1.data() + size_t(prev_b) * 256;
            int32_t* q2 = lp2.data() + size_t(prev_b) * 256;
            for (int b = 7; b >= 0; --b) node = (node << 1) | ds.bit(q1, q2, node);
            buf[i] = uint8_t(node - 256);
            prev_m = 0;
            ++i;
        }
    }
    rgb.resize(HW * 3);
    for (int y = 0; y < H; ++y) {
        const uint8_t* sr = buf.data() + size_t(y) * Wb;
        uint8_t* dr = rgb.data() + size_t(y) * W * 3;
        for (int x = 0; x < W; ++x) {
            uint32_t c = pal[(sr[x >> 3] >> (7 - (x & 7))) & 1];
            dr[x * 3] = uint8_t(c >> 16);
            dr[x * 3 + 1] = uint8_t(c >> 8);
            dr[x * 3 + 2] = uint8_t(c);
        }
    }
    return 0;
}

// submode 1: Palette-V3 2D-LZ77 + Color Cache + Hash2/3/4 + 32-dcache
inline std::vector<uint8_t> enc_palette(const uint16_t* idx, int H, int W, int npal, const uint32_t* spal, int cc_bits = 6) {
    const size_t HW = size_t(H) * W;
    std::vector<uint8_t> hdr;
    hdr.push_back(uint8_t((npal - 1) & 0xFF));
    hdr.push_back(uint8_t(((npal - 1) >> 8) & 0xFF));
    hdr.push_back(1); // submode = 1
    hdr.push_back(uint8_t(cc_bits));
    if (npal <= 64) {
        for (int k = 0; k < npal; ++k) {
            hdr.push_back(uint8_t(spal[k] >> 16));
            hdr.push_back(uint8_t(spal[k] >> 8));
            hdr.push_back(uint8_t(spal[k]));
        }
    }
    if (npal == 1) { hdr.resize(hdr.size() + 5, 0); return hdr; }

    EncState rc(HW / 8 + 4096);
    if (npal > 64) enc_pal_rgb(rc, spal, npal);

    constexpr int NP = 4096;
    std::vector<int32_t> p1(NP, 16384), p2(NP, 16384);
    int nbits = 0;
    while ((1 << nbits) < npal) ++nbits;
    const int cc_sz = 1 << cc_bits;
    std::vector<int32_t> cc(cc_sz, -1);
    std::vector<int32_t> ccp1(size_t(cc_sz) * 2, 16384), ccp2(size_t(cc_sz) * 2, 16384);
    const bool use_tree = (npal <= 64);
    std::vector<int32_t> bp1, bp2;
    if (use_tree) {
        size_t tctx = (npal <= 16) ? 256u : 2048u;
        bp1.assign(tctx * (size_t(1) << nbits), 16384);
        bp2.assign(tctx * (size_t(1) << nbits), 16384);
    }

    const int d_cands[16] = {
        W - 1, W + 1, 2, W - 2, W + 2, 2 * W, 3, 4,
        2 * W - 1, 2 * W + 1, W - 3, W + 3, 3 * W, 2 * W - 2, 2 * W + 2, 5
    };
    static constexpr int DC = 32;
    uint32_t dc[DC];
    for (int k = 0; k < DC; ++k) dc[k] = uint32_t(k < 16 ? (k + 1) : (k - 15) * W);

    constexpr int H3SZ = 65536, H3W = 8;
    std::vector<int32_t> ht3(H3SZ * H3W, -1);
    std::vector<int32_t> ht4(H3SZ * 4, -1);
    std::vector<int32_t> ht2(H3SZ * 4, -1);
    std::vector<int32_t> row_ht(16384, -1);
    std::vector<int16_t> pred_ht1(8192, -1), pred_ht2(8192, -1), pred_ht3(8192, -1);
    uint16_t mtf[16]{};
    int nm = 0;

    auto h2 = [&](size_t p) { return uint32_t(((uint64_t(idx[p]) | (uint64_t(idx[p + 1]) << 16)) * 11400714819323198485ULL) >> 48); };
    auto h3 = [&](size_t p) { return uint32_t(((uint64_t(idx[p]) | (uint64_t(idx[p + 1]) << 16) | (uint64_t(idx[p + 2]) << 32)) * 11400714819323198485ULL) >> 48); };
    auto h4 = [&](size_t p) {
        uint64_t v = uint64_t(idx[p]) | (uint64_t(idx[p + 1]) << 12) | (uint64_t(idx[p + 2]) << 24) | (uint64_t(idx[p + 3]) << 36);
        return uint32_t((v * 11400714819323198485ULL) >> 48);
    };
    auto ml = [&](size_t ref, size_t pos, size_t lim) {
        size_t l = 0;
        while (l < lim && idx[ref + l] == idx[pos + l]) ++l;
        return l;
    };
    auto insert_h = [&](size_t p) {
        if (p + 2 <= HW) {
            size_t b = size_t(h2(p)) * 4;
            if (ht2[b] != int32_t(p)) { ht2[b + 3] = ht2[b + 2]; ht2[b + 2] = ht2[b + 1]; ht2[b + 1] = ht2[b]; ht2[b] = int32_t(p); }
        }
        if (p + 3 <= HW) {
            size_t b = size_t(h3(p)) * H3W;
            if (ht3[b] != int32_t(p)) { for (int w = H3W - 1; w > 0; --w) ht3[b + w] = ht3[b + w - 1]; ht3[b] = int32_t(p); }
        }
        if (p + 4 <= HW) {
            size_t b = size_t(h4(p)) * 4;
            if (ht4[b] != int32_t(p)) { ht4[b + 3] = ht4[b + 2]; ht4[b + 2] = ht4[b + 1]; ht4[b + 1] = ht4[b]; ht4[b] = int32_t(p); }
        }
        if (p % size_t(W) == 0 && p + 8 <= HW) {
            uint32_t rh = 2166136261u;
            for (int k = 0; k < 8; ++k) rh = (rh ^ idx[p + k]) * 16777619u;
            row_ht[rh & 16383u] = int32_t(p);
        }
    };
    auto est_dist_bits = [&](int kind, int arg, uint32_t dist) -> double {
        if (kind == 0) return 2.0;
        if (kind == 1) return 2.5;
        if (kind == 2) return 4.0 + 1.2 * log2_about(uint32_t(arg + 2));
        if (kind == 3) return 5.5 + 1.0 * log2_about(uint32_t(arg + 2));
        return 7.5 + 1.15 * log2_about(dist + 1);
    };
    auto est_score = [&](size_t l, int kind, int arg, uint32_t dist) -> double {
        double lit_b = (npal <= 16) ? 1.8 : ((npal <= 64) ? 2.5 : 4.2);
        return double(l) * lit_b - (est_dist_bits(kind, arg, dist) + 1.5 + 1.3 * log2_about(uint32_t(l)));
    };
    auto find_best = [&](size_t i, size_t& out_len, int& out_kind, int& out_arg, uint32_t& out_dist) {
        out_len = 0; out_kind = -1; out_arg = 0; out_dist = 0;
        double bscore = 0.0;
        auto consider = [&](size_t l, int kind, int arg, uint32_t dist) {
            if (l == 0) return;
            double sc = est_score(l, kind, arg, dist);
            if (sc > bscore) { bscore = sc; out_len = l; out_kind = kind; out_arg = arg; out_dist = dist; }
        };
        const size_t lim = std::min<size_t>(HW - i, 65535);
        if (i >= 1 && idx[i] == idx[i - 1]) consider(ml(i - 1, i, lim), 0, 0, 1);
        if (i >= size_t(W) && idx[i] == idx[i - W]) consider(ml(i - W, i, lim), 1, 0, uint32_t(W));
        for (int k = 0; k < DC; ++k) {
            uint32_t d = dc[k];
            if (!d || d == 1 || d == uint32_t(W) || size_t(d) > i || idx[i] != idx[i - d]) continue;
            size_t l = ml(i - d, i, lim);
            if (l >= 2) consider(l, 2, k, d);
        }
        for (int k = 0; k < 16; ++k) {
            int dd = d_cands[k];
            if (dd <= 0 || size_t(dd) > i) continue;
            uint32_t d = uint32_t(dd);
            if (idx[i] != idx[i - d]) continue;
            size_t l = ml(i - d, i, lim);
            if (l >= 2) consider(l, 3, k, d);
        }
        if (i + 4 <= HW) {
            size_t b = size_t(h4(i)) * 4;
            for (int w = 0; w < 4; ++w) {
                int32_t ref = ht4[b + w];
                if (ref < 0 || size_t(ref) >= i) continue;
                uint32_t d = uint32_t(i - size_t(ref));
                if (d >= (1u << 22)) continue;
                if (idx[ref] != idx[i] || idx[ref + 1] != idx[i + 1] || idx[ref + 2] != idx[i + 2] || idx[ref + 3] != idx[i + 3]) continue;
                consider(ml(size_t(ref), i, lim), 4, 0, d);
            }
        }
        if (i + 3 <= HW && out_len < 65535) {
            size_t b = size_t(h3(i)) * H3W;
            for (int w = 0; w < H3W; ++w) {
                int32_t ref = ht3[b + w];
                if (ref < 0 || size_t(ref) >= i) continue;
                uint32_t d = uint32_t(i - size_t(ref));
                if (d >= (1u << 22)) continue;
                if (idx[ref] != idx[i] || idx[ref + 1] != idx[i + 1] || idx[ref + 2] != idx[i + 2]) continue;
                consider(ml(size_t(ref), i, lim), 4, 0, d);
            }
        }
        if (i + 2 <= HW && out_len < 6) {
            size_t b = size_t(h2(i)) * 4;
            for (int w = 0; w < 4; ++w) {
                int32_t ref = ht2[b + w];
                if (ref < 0 || size_t(ref) >= i) continue;
                uint32_t d = uint32_t(i - size_t(ref));
                if (d >= 4096) continue;
                if (idx[ref] != idx[i] || idx[ref + 1] != idx[i + 1]) continue;
                size_t l = ml(size_t(ref), i, lim);
                if (l >= 2) consider(l, 4, 0, d);
            }
        }
        if (i % size_t(W) == 0 && i + 8 <= HW) {
            uint32_t rh = 2166136261u;
            for (int k = 0; k < 8; ++k) rh = (rh ^ idx[i + k]) * 16777619u;
            int32_t ref = row_ht[rh & 16383u];
            if (ref >= 0 && i > size_t(ref) && i - size_t(ref) < (1u << 22)) {
                size_t l = ml(size_t(ref), i, lim);
                if (l >= 8) consider(l, 4, 0, uint32_t(i - size_t(ref)));
            }
        }
    };
    auto cc_hash = [&](int v) -> int {
        return int((spal[v] * 0x1e35a7bdU) >> (32 - cc_bits));
    };
    auto emit_lit = [&](size_t i, int prev_m) {
        int y = int(i / size_t(W)), x = int(i % size_t(W));
        int v = int(idx[i]);
        if (use_tree) {
            int w = x ? int(idx[i - 1]) : 0;
            int n = y ? int(idx[i - W]) : 0;
            int ctx = (npal <= 16) ? ((w << 4) | n) : int((uint32_t(w * 131 + n * 37 + ((x && y) ? int(idx[i - W - 1]) : w) * 7) * 2654435761U) >> 21);
            int stride = 1 << nbits;
            int32_t* q1 = bp1.data() + size_t(ctx) * stride;
            int32_t* q2 = bp2.data() + size_t(ctx) * stride;
            int node = 1;
            for (int b = nbits - 1; b >= 0; --b) {
                int bit = (v >> b) & 1;
                rc.bit_sharp(q1, q2, node, bit);
                node = (node << 1) | bit;
            }
            return;
        }
        int left = x ? int(idx[i - 1]) : 0;
        int up = y ? int(idx[i - W]) : 0;
        int ul = (x && y) ? int(idx[i - W - 1]) : left;
        int ur = (y && x + 1 < W) ? int(idx[i - W + 1]) : up;
        int h = int(((uint32_t(left * 131 + up * 37 + ul * 7) * 2654435761U) >> 19) & 8191u);
        int cands[24]; int nc = 0;
        auto push_c = [&](int c) {
            if (c < 0 || c >= npal) return;
            for (int k = 0; k < nc; ++k) if (cands[k] == c) return;
            cands[nc++] = c;
        };
        push_c(left); push_c(up); push_c(ul); push_c(ur);
        push_c(pred_ht1[h]); push_c(pred_ht2[h]); push_c(pred_ht3[h]);
        for (int k = 0; k < nm; ++k) push_c(mtf[k]);
        int found = -1;
        for (int k = 0; k < nc; ++k) if (cands[k] == v) { found = k; break; }
        int cctx = 1024 + ((left != up) ? 2 : 0) + prev_m;
        if (found >= 0) {
            rc.bit(p1.data(), p2.data(), cctx, 1);
            if (found == 0) {
                rc.bit(p1.data(), p2.data(), 1032 + prev_m, 0);
            } else {
                rc.bit(p1.data(), p2.data(), 1032 + prev_m, 1);
                put_vli(rc, p1.data(), p2.data(), 1040, 6, uint32_t(found - 1));
            }
        } else {
            rc.bit(p1.data(), p2.data(), cctx, 0);
            int chs = cc_hash(v);
            int cchk = (cc[chs] == v) ? 1 : 0;
            rc.bit(p1.data(), p2.data(), 1100 + ((left != up) ? 1 : 0), cchk);
            if (cchk) {
                put_tree(rc, ccp1.data(), ccp2.data(), 0, cc_bits, uint32_t(chs));
            } else {
                int pred = pal_med(left, up, ul);
                int d = v - pred;
                if (d > npal / 2) d -= npal;
                if (d < -npal / 2) d += npal;
                int dctx = 1120 + ((left != up) ? 16 : 0) + prev_m * 8;
                if (d == 0) rc.bit(p1.data(), p2.data(), dctx, 0);
                else {
                    rc.bit(p1.data(), p2.data(), dctx, 1);
                    rc.bit(p1.data(), p2.data(), dctx + 1, d < 0 ? 1 : 0);
                    put_vli(rc, p1.data(), p2.data(), 1168 + ((left != up) ? 32 : 0), 11, uint32_t(std::abs(d) - 1));
                }
            }
        }
        cc[cc_hash(v)] = v;
        if (pred_ht1[h] != v) { pred_ht3[h] = pred_ht2[h]; pred_ht2[h] = pred_ht1[h]; pred_ht1[h] = int16_t(v); }
        int mp = -1;
        for (int k = 0; k < nm; ++k) if (mtf[k] == uint16_t(v)) { mp = k; break; }
        if (mp < 0) { if (nm < 16) ++nm; mp = nm - 1; }
        for (int k = mp; k > 0; --k) mtf[k] = mtf[k - 1];
        mtf[0] = uint16_t(v);
    };

    int prev_m = 0;
    size_t i = 0;
    while (i < HW) {
        size_t blen = 0; int bkind = -1, barg = 0; uint32_t bdist = 0;
        find_best(i, blen, bkind, barg, bdist);
        bool accept = (bkind >= 0);
        if (accept && blen >= 2 && blen < 16 && i + 1 < HW) {
            insert_h(i);
            size_t blen2 = 0; int bkind2 = -1, barg2 = 0; uint32_t bdist2 = 0;
            find_best(i + 1, blen2, bkind2, barg2, bdist2);
            if (bkind2 >= 0 && est_score(blen2, bkind2, barg2, bdist2) > est_score(blen, bkind, barg, bdist) + 1.5)
                accept = false;
        }
        int y = int(i / size_t(W)), x = int(i % size_t(W));
        int left = x ? int(idx[i - 1]) : 0;
        int up = y ? int(idx[i - W]) : 0;
        int ul = (x && y) ? int(idx[i - W - 1]) : left;
        int mctx = (prev_m << 2) | ((left == up) ? 2 : 0) | ((left == ul) ? 1 : 0);
        if (accept) {
            rc.bit(p1.data(), p2.data(), mctx, 1);
            if (bkind == 0 || bkind == 1) {
                rc.bit(p1.data(), p2.data(), 16 + prev_m, 0);
                rc.bit(p1.data(), p2.data(), 24 + prev_m, bkind);
            } else {
                rc.bit(p1.data(), p2.data(), 16 + prev_m, 1);
                if (bkind == 2) {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 0);
                    put_tree(rc, p1.data(), p2.data(), 64, 5, uint32_t(barg));
                } else if (bkind == 3) {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 1);
                    rc.bit(p1.data(), p2.data(), 48, 0);
                    put_tree(rc, p1.data(), p2.data(), 128, 4, uint32_t(barg));
                } else {
                    rc.bit(p1.data(), p2.data(), 32 + prev_m, 1);
                    rc.bit(p1.data(), p2.data(), 48, 1);
                    put_vli(rc, p1.data(), p2.data(), 200, 18, bdist - 1);
                }
            }
            if (bkind >= 2) dcache_push_n(dc, DC, bdist);
            int lc = (bkind == 0) ? 0 : (bkind == 1 ? 1 : (bkind == 2 ? 2 : 3));
            put_vli(rc, p1.data(), p2.data(), 320 + lc * 48, 12, uint32_t(blen - 1));
            size_t step = (blen > 256) ? (blen >> 6) : 1;
            for (size_t k = 0; k < blen; k += step) {
                insert_h(i + k);
                if (!use_tree) cc[cc_hash(idx[i + k])] = idx[i + k];
            }
            prev_m = 1;
            i += blen;
        } else {
            rc.bit(p1.data(), p2.data(), mctx, 0);
            emit_lit(i, prev_m);
            insert_h(i);
            prev_m = 0;
            ++i;
        }
    }
    rc.finish();
    hdr.insert(hdr.end(), rc.out.begin(), rc.out.end());
    return hdr;
}

inline int dec_palette(const uint8_t* body, size_t blen, int H, int W, std::vector<uint8_t>& rgb) {
    if (blen < 4) return 1;
    const int npal = int(uint16_t(body[0]) | (uint16_t(body[1]) << 8)) + 1;
    const int cc_bits = int(body[3]);
    if (npal < 1 || npal > 4096 || cc_bits < 4 || cc_bits > 10) return 2;
    const size_t HW = size_t(H) * W;
    size_t pos = 4;
    std::vector<uint32_t> pal(npal, 0);
    if (npal <= 64) {
        if (blen < pos + size_t(npal) * 3 + 5) return 4;
        for (int k = 0; k < npal; ++k) {
            pal[k] = (uint32_t(body[pos + k * 3]) << 16) | (uint32_t(body[pos + k * 3 + 1]) << 8) | uint32_t(body[pos + k * 3 + 2]);
        }
        pos += size_t(npal) * 3;
    } else if (blen < pos + 5) {
        return 4;
    }
    if (npal == 1) {
        rgb.resize(HW * 3);
        uint8_t r = uint8_t(pal[0] >> 16), g = uint8_t(pal[0] >> 8), b = uint8_t(pal[0]);
        for (size_t j = 0; j < HW; ++j) { rgb[j * 3] = r; rgb[j * 3 + 1] = g; rgb[j * 3 + 2] = b; }
        return 0;
    }

    DecState ds(body + pos, blen - pos);
    if (npal > 64) {
        int err = dec_pal_rgb(ds, pal.data(), npal);
        if (err != 0) return err;
    }

    constexpr int NP = 4096;
    std::vector<int32_t> p1(NP, 16384), p2(NP, 16384);
    int nbits = 0;
    while ((1 << nbits) < npal) ++nbits;
    const int cc_sz = 1 << cc_bits;
    std::vector<int32_t> cc(cc_sz, -1);
    std::vector<int32_t> ccp1(size_t(cc_sz) * 2, 16384), ccp2(size_t(cc_sz) * 2, 16384);
    const bool use_tree = (npal <= 64);
    std::vector<int32_t> bp1, bp2;
    if (use_tree) {
        size_t tctx = (npal <= 16) ? 256u : 2048u;
        bp1.assign(tctx * (size_t(1) << nbits), 16384);
        bp2.assign(tctx * (size_t(1) << nbits), 16384);
    }

    const int d_cands[16] = {
        W - 1, W + 1, 2, W - 2, W + 2, 2 * W, 3, 4,
        2 * W - 1, 2 * W + 1, W - 3, W + 3, 3 * W, 2 * W - 2, 2 * W + 2, 5
    };
    static constexpr int DC = 32;
    uint32_t dc[DC];
    for (int k = 0; k < DC; ++k) dc[k] = uint32_t(k < 16 ? (k + 1) : (k - 15) * W);

    std::vector<int16_t> pred_ht1(8192, -1), pred_ht2(8192, -1), pred_ht3(8192, -1);
    uint16_t mtf[16]{};
    int nm = 0;
    std::vector<uint16_t> idx(HW);
    auto cc_hash = [&](int v) -> int {
        return int((pal[v] * 0x1e35a7bdU) >> (32 - cc_bits));
    };

    int prev_m = 0;
    size_t i = 0;
    while (i < HW) {
        if (__builtin_expect(ds.corrupt, 0)) return 8;
        int y = int(i / size_t(W)), x = int(i % size_t(W));
        int left = x ? int(idx[i - 1]) : 0;
        int up = y ? int(idx[i - W]) : 0;
        int ul = (x && y) ? int(idx[i - W - 1]) : left;
        int mctx = (prev_m << 2) | ((left == up) ? 2 : 0) | ((left == ul) ? 1 : 0);
        if (ds.bit(p1.data(), p2.data(), mctx)) {
            int merr = 0;
            uint32_t dist = 0;
            int lc = 0;
            if (!ds.bit(p1.data(), p2.data(), 16 + prev_m)) {
                int k = ds.bit(p1.data(), p2.data(), 24 + prev_m);
                dist = (k == 0) ? 1u : uint32_t(W);
                lc = k;
            } else if (!ds.bit(p1.data(), p2.data(), 32 + prev_m)) {
                uint32_t dc_i = get_tree(ds, p1.data(), p2.data(), 64, 5);
                if (dc_i >= DC) return 5;
                dist = dc[dc_i];
                lc = 2;
            } else if (!ds.bit(p1.data(), p2.data(), 48)) {
                uint32_t sp_i = get_tree(ds, p1.data(), p2.data(), 128, 4);
                if (sp_i >= 16 || d_cands[sp_i] <= 0) return 6;
                dist = uint32_t(d_cands[sp_i]);
                lc = 3;
            } else {
                uint32_t d0 = get_vli(ds, p1.data(), p2.data(), 200, 18, 23, merr);
                if (merr || d0 >= (1u << 22)) return 7;
                dist = d0 + 1;
                lc = 3;
            }
            if (lc >= 2) dcache_push_n(dc, DC, dist);
            uint32_t l0 = get_vli(ds, p1.data(), p2.data(), 320 + lc * 48, 12, 17, merr);
            if (merr || l0 >= 65535u) return 9;
            size_t len = size_t(l0) + 1;
            if (dist == 0 || size_t(dist) > i || i + len > HW) return 10;
            for (size_t k = 0; k < len; ++k) idx[i + k] = idx[i + k - dist];
            if (!use_tree) {
                size_t step = (len > 256) ? (len >> 6) : 1;
                for (size_t k = 0; k < len; k += step) cc[cc_hash(idx[i + k])] = idx[i + k];
            }
            prev_m = 1;
            i += len;
        } else {
            int v = 0;
            if (use_tree) {
                int ctx = (npal <= 16) ? ((left << 4) | up) : int((uint32_t(left * 131 + up * 37 + ul * 7) * 2654435761U) >> 21);
                int stride = 1 << nbits;
                int32_t* q1 = bp1.data() + size_t(ctx) * stride;
                int32_t* q2 = bp2.data() + size_t(ctx) * stride;
                int node = 1;
                for (int b = nbits - 1; b >= 0; --b) node = (node << 1) | ds.bit_sharp(q1, q2, node);
                v = node - stride;
                if (v < 0 || v >= npal) return 11;
            } else {
                int ur = (y && x + 1 < W) ? int(idx[i - W + 1]) : up;
                int h = int(((uint32_t(left * 131 + up * 37 + ul * 7) * 2654435761U) >> 19) & 8191u);
                int cctx = 1024 + ((left != up) ? 2 : 0) + prev_m;
                if (ds.bit(p1.data(), p2.data(), cctx)) {
                    int cands[24]; int nc = 0;
                    auto push_c = [&](int c) {
                        if (c < 0 || c >= npal) return;
                        for (int k = 0; k < nc; ++k) if (cands[k] == c) return;
                        cands[nc++] = c;
                    };
                    push_c(left); push_c(up); push_c(ul); push_c(ur);
                    push_c(pred_ht1[h]); push_c(pred_ht2[h]); push_c(pred_ht3[h]);
                    for (int k = 0; k < nm; ++k) push_c(mtf[k]);
                    int found = 0;
                    if (ds.bit(p1.data(), p2.data(), 1032 + prev_m)) {
                        int merr = 0;
                        uint32_t f0 = get_vli(ds, p1.data(), p2.data(), 1040, 6, 6, merr);
                        if (merr) return 12;
                        found = int(f0) + 1;
                    }
                    if (found < 0 || found >= nc) return 12;
                    v = cands[found];
                } else {
                    if (ds.bit(p1.data(), p2.data(), 1100 + ((left != up) ? 1 : 0))) {
                        uint32_t chs = get_tree(ds, ccp1.data(), ccp2.data(), 0, cc_bits);
                        if (chs >= uint32_t(cc_sz) || cc[chs] < 0 || cc[chs] >= npal) return 13;
                        v = cc[chs];
                    } else {
                        int pred = pal_med(left, up, ul);
                        int dctx = 1120 + ((left != up) ? 16 : 0) + prev_m * 8;
                        if (!ds.bit(p1.data(), p2.data(), dctx)) {
                            v = std::clamp(pred, 0, npal - 1);
                        } else {
                            bool neg = ds.bit(p1.data(), p2.data(), dctx + 1) != 0;
                            int merr = 0;
                            uint32_t m0 = get_vli(ds, p1.data(), p2.data(), 1168 + ((left != up) ? 32 : 0), 11, 13, merr);
                            if (merr || m0 >= uint32_t(npal)) return 15;
                            int mag = int(m0) + 1;
                            v = pred + (neg ? -mag : mag);
                            while (v < 0) v += npal;
                            while (v >= npal) v -= npal;
                        }
                    }
                }
                cc[cc_hash(v)] = v;
                if (pred_ht1[h] != v) { pred_ht3[h] = pred_ht2[h]; pred_ht2[h] = pred_ht1[h]; pred_ht1[h] = int16_t(v); }
                int mp = -1;
                for (int k = 0; k < nm; ++k) if (mtf[k] == uint16_t(v)) { mp = k; break; }
                if (mp < 0) { if (nm < 16) ++nm; mp = nm - 1; }
                for (int k = mp; k > 0; --k) mtf[k] = mtf[k - 1];
                mtf[0] = uint16_t(v);
            }
            idx[i] = uint16_t(v);
            prev_m = 0;
            ++i;
        }
    }
    rgb.resize(HW * 3);
    for (size_t j = 0; j < HW; ++j) {
        uint32_t c = pal[idx[j]];
        rgb[j * 3] = uint8_t(c >> 16);
        rgb[j * 3 + 1] = uint8_t(c >> 8);
        rgb[j * 3 + 2] = uint8_t(c);
    }
    return 0;
}

} // namespace

std::vector<uint8_t> encode_palette(const uint8_t* rgb, int H, int W) {
    const size_t HW = size_t(H) * W;
    uint32_t pal[4096]{};
    int npal = 0;
    constexpr uint32_t HTSZ = 16384;
    std::vector<uint32_t> ht_key(HTSZ, 0);
    std::vector<int16_t> ht_val(HTSZ, -1);
    std::vector<uint16_t> idx(HW);
    for (size_t i = 0; i < HW; ++i) {
        uint32_t col = (uint32_t(rgb[i * 3]) << 16) | (uint32_t(rgb[i * 3 + 1]) << 8) | uint32_t(rgb[i * 3 + 2]);
        uint32_t h = (col * 2654435761U) >> 18;
        for (;;) {
            if (ht_val[h] < 0) {
                if (npal >= 4096) return {};
                ht_key[h] = col; ht_val[h] = static_cast<int16_t>(npal);
                pal[npal] = col; idx[i] = static_cast<uint16_t>(npal++);
                break;
            }
            if (ht_key[h] == col) { idx[i] = static_cast<uint16_t>(ht_val[h]); break; }
            h = (h + 1) & (HTSZ - 1);
        }
    }
    std::vector<uint32_t> spal(npal);
    std::vector<uint16_t> remap(npal);
    if (npal == 2) {
        auto lum = [](uint32_t c) { return ((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255); };
        int o0 = (lum(pal[0]) <= lum(pal[1])) ? 0 : 1;
        spal[0] = pal[o0]; spal[1] = pal[1 - o0];
        remap[o0] = 0; remap[1 - o0] = 1;
    } else if (npal <= 256) {
        std::vector<uint8_t> used(npal, 0);
        int cur_c = 0;
        auto lum = [&](int id) { uint32_t c = pal[id]; return ((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255); };
        for (int k = 1; k < npal; ++k) if (lum(k) < lum(cur_c)) cur_c = k;
        spal[0] = pal[cur_c]; remap[cur_c] = 0; used[cur_c] = 1;
        for (int step = 1; step < npal; ++step) {
            uint32_t pc = pal[cur_c];
            int r0 = (pc >> 16) & 255, g0 = (pc >> 8) & 255, b0 = pc & 255;
            int best_k = 0, best_d = 1000000000;
            for (int k = 0; k < npal; ++k) {
                if (used[k]) continue;
                uint32_t qc = pal[k];
                int d = std::abs(r0 - int((qc >> 16) & 255)) + std::abs(g0 - int((qc >> 8) & 255)) + std::abs(b0 - int(qc & 255));
                if (d < best_d) { best_d = d; best_k = k; }
            }
            spal[step] = pal[best_k]; remap[best_k] = uint16_t(step); used[best_k] = 1; cur_c = best_k;
        }
    } else {
        std::vector<int> order(npal);
        for (int k = 0; k < npal; ++k) order[k] = k;
        auto lum = [](uint32_t c) { return (((c >> 16) & 255) * 77 + ((c >> 8) & 255) * 150 + (c & 255) * 29); };
        std::sort(order.begin(), order.end(), [&](int a, int b) {
            int la = lum(pal[a]), lb = lum(pal[b]);
            return (la != lb) ? (la < lb) : (pal[a] < pal[b]);
        });
        for (int k = 0; k < npal; ++k) { spal[k] = pal[order[k]]; remap[order[k]] = uint16_t(k); }
    }
    for (size_t i = 0; i < HW; ++i) idx[i] = remap[idx[i]];
    if (npal == 2) {
        std::vector<uint8_t> bidx(HW);
        for (size_t i = 0; i < HW; ++i) bidx[i] = uint8_t(idx[i] & 1);
        return enc_two(bidx.data(), H, W, spal[0], spal[1]);
    }
    return enc_palette(idx.data(), H, W, npal, spal.data(), 6);
}

// submode 2: Screen-V3 true-color fixed-boundary MED + sparse delta-x + 16-entry residual MTF cache
std::vector<uint8_t> encode_true_colour(const uint8_t* rgb, int H, int W) {
    const size_t rb = size_t(W) * 3;
    EncState rc(size_t(H) * W / 16 + 4096);
    std::vector<int32_t> p1(4096, 16384), p2(4096, 16384);
    for (int i = 0; i < 4096; ++i) { p1[i] = 28000; p2[i] = 28000; }
    for (int i = 0; i < 128; ++i) { p1[i] = 16384; p2[i] = 16384; }
    auto med = [&](int y, int x, int c) -> int {
        const size_t i = (size_t(y) * W + x) * 3 + c;
        if (y == 0) return x ? rgb[i - 3] : 0;
        if (x == 0) return rgb[i - rb];
        int w = rgb[i - 3], n = rgb[i - rb], nw = rgb[i - rb - 3];
        int mn = w < n ? w : n, mx = w > n ? w : n;
        return (nw >= mx) ? mn : ((nw <= mn) ? mx : (w + n - nw));
    };
    std::vector<int32_t> row_ht(4096, -1);
    std::vector<uint64_t> row_h(H, 0);
    int rcache[16][3]{};
    int rcn = 0;
    struct NZ { int x; int8_t a, b, c; };
    std::vector<NZ> nzs;
    nzs.reserve(W);
    for (int y = 0; y < H; ++y) {
        const uint8_t* row = rgb + size_t(y) * rb;
        uint64_t h = 1469598103934665603ULL;
        for (size_t k = 0; k < rb; ++k) h = (h ^ row[k]) * 1099511628211ULL;
        row_h[y] = h;
        if (y > 0 && std::memcmp(row, row - rb, rb) == 0) {
            rc.bit(p1.data(), p2.data(), 0, 1);
            continue;
        }
        rc.bit(p1.data(), p2.data(), 0, 0);
        int cand = row_ht[h & 4095u];
        row_ht[h & 4095u] = y;
        if (cand >= 0 && cand < y && row_h[cand] == h && std::memcmp(row, rgb + size_t(cand) * rb, rb) == 0) {
            rc.bit(p1.data(), p2.data(), 1, 1);
            put_vli(rc, p1.data(), p2.data(), 8, 12, uint32_t(y - cand - 1));
            continue;
        }
        rc.bit(p1.data(), p2.data(), 1, 0);
        nzs.clear();
        for (int x = 0; x < W; ++x) {
            const size_t p = size_t(x) * 3;
            int dg = int(row[p + 1]) - med(y, x, 1);
            int dr = int(row[p]) - med(y, x, 0);
            int db = int(row[p + 2]) - med(y, x, 2);
            if ((dg | dr | db) != 0) {
                auto wrap = [](int v) { v &= 255; return int8_t(v >= 128 ? v - 256 : v); };
                nzs.push_back({x, wrap(dg), wrap(dr - dg), wrap(db - dg)});
            }
        }
        if (nzs.empty()) {
            rc.bit(p1.data(), p2.data(), 2, 1);
            continue;
        }
        rc.bit(p1.data(), p2.data(), 2, 0);
        put_vli(rc, p1.data(), p2.data(), 32, 12, uint32_t(nzs.size() - 1));
        int px = -1;
        int prev_dx = 0;
        for (size_t k = 0; k < nzs.size(); ++k) {
            int dx = nzs[k].x - px - 1;
            px = nzs[k].x;
            int dxs = (k > 0 && dx == prev_dx) ? 1 : 0;
            rc.bit(p1.data(), p2.data(), 128 + (prev_dx < 8 ? prev_dx : 8), dxs);
            if (!dxs) put_vli(rc, p1.data(), p2.data(), 160, 12, uint32_t(dx));
            prev_dx = dx;
            int hit = -1;
            for (int j = 0; j < rcn; ++j) {
                if (rcache[j][0] == nzs[k].a && rcache[j][1] == nzs[k].b && rcache[j][2] == nzs[k].c) { hit = j; break; }
            }
            if (hit >= 0) {
                rc.bit(p1.data(), p2.data(), 256, 1);
                put_vli(rc, p1.data(), p2.data(), 260, 6, uint32_t(hit));
            } else {
                rc.bit(p1.data(), p2.data(), 256, 0);
                int vals[3] = {nzs[k].a, nzs[k].b, nzs[k].c};
                for (int c = 0; c < 3; ++c) {
                    int v = vals[c];
                    int rbase = 512 + c * 64;
                    if (v == 0) rc.bit(p1.data(), p2.data(), rbase, 0);
                    else {
                        rc.bit(p1.data(), p2.data(), rbase, 1);
                        rc.bit(p1.data(), p2.data(), rbase + 1, v < 0 ? 1 : 0);
                        put_vli(rc, p1.data(), p2.data(), rbase + 2, 8, uint32_t(std::abs(v) - 1));
                    }
                }
            }
            int pos = hit >= 0 ? hit : (rcn < 16 ? rcn++ : 15);
            for (int j = pos; j > 0; --j) {
                rcache[j][0] = rcache[j - 1][0]; rcache[j][1] = rcache[j - 1][1]; rcache[j][2] = rcache[j - 1][2];
            }
            rcache[0][0] = nzs[k].a; rcache[0][1] = nzs[k].b; rcache[0][2] = nzs[k].c;
        }
    }
    rc.finish();
    std::vector<uint8_t> out;
    out.reserve(3 + rc.out.size());
    out.push_back(0); out.push_back(0); out.push_back(2); // submode = 2
    out.insert(out.end(), rc.out.begin(), rc.out.end());
    return out;
}

namespace {
inline int dec_true_colour(const uint8_t* body, size_t blen, int H, int W, std::vector<uint8_t>& rgb) {
    if (blen < 3 + 5) return 1;
    const size_t HW = size_t(H) * W;
    const size_t rb = size_t(W) * 3;
    rgb.assign(HW * 3, 0);
    DecState ds(body + 3, blen - 3);
    std::vector<int32_t> p1(4096, 16384), p2(4096, 16384);
    for (int i = 0; i < 4096; ++i) { p1[i] = 28000; p2[i] = 28000; }
    for (int i = 0; i < 128; ++i) { p1[i] = 16384; p2[i] = 16384; }
    auto med = [&](int y, int x, int c) -> int {
        const size_t i = (size_t(y) * W + x) * 3 + c;
        if (y == 0) return x ? rgb[i - 3] : 0;
        if (x == 0) return rgb[i - rb];
        int w = rgb[i - 3], n = rgb[i - rb], nw = rgb[i - rb - 3];
        int mn = w < n ? w : n, mx = w > n ? w : n;
        return (nw >= mx) ? mn : ((nw <= mn) ? mx : (w + n - nw));
    };
    int rcache[16][3]{};
    int rcn = 0;
    for (int y = 0; y < H; ++y) {
        if (__builtin_expect(ds.corrupt, 0)) return 8;
        uint8_t* row = rgb.data() + size_t(y) * rb;
        if (ds.bit(p1.data(), p2.data(), 0)) {
            if (y == 0) return 2;
            std::memcpy(row, row - rb, rb);
            continue;
        }
        if (ds.bit(p1.data(), p2.data(), 1)) {
            int merr = 0;
            uint32_t d0 = get_vli(ds, p1.data(), p2.data(), 8, 12, 17, merr);
            if (merr || d0 >= uint32_t(y)) return 3;
            std::memcpy(row, rgb.data() + size_t(y - 1 - int(d0)) * rb, rb);
            continue;
        }
        for (int x = 0; x < W; ++x) {
            const size_t p = size_t(x) * 3;
            row[p] = uint8_t(med(y, x, 0));
            row[p + 1] = uint8_t(med(y, x, 1));
            row[p + 2] = uint8_t(med(y, x, 2));
        }
        if (ds.bit(p1.data(), p2.data(), 2)) continue;
        int merr = 0;
        uint32_t n0 = get_vli(ds, p1.data(), p2.data(), 32, 12, 17, merr);
        if (merr || n0 >= uint32_t(W)) return 4;
        const size_t n_nz = size_t(n0) + 1;
        int px = -1;
        int prev_dx = 0;
        for (size_t k = 0; k < n_nz; ++k) {
            if (__builtin_expect(ds.corrupt, 0)) return 8;
            int dx = prev_dx;
            if (ds.bit(p1.data(), p2.data(), 128 + (prev_dx < 8 ? prev_dx : 8))) {
                if (k == 0) return 5;
            } else {
                uint32_t dxu = get_vli(ds, p1.data(), p2.data(), 160, 12, 17, merr);
                if (merr || dxu >= uint32_t(W)) return 5;
                dx = int(dxu);
            }
            if (px + dx + 1 >= W) return 6;
            const int x_cur = px + dx + 1;
            // Re-fill MED prediction for positions (px+1 .. x_cur) if earlier pixel modified row!
            if (k > 0) {
                for (int xx = px + 1; xx <= x_cur; ++xx) {
                    const size_t p = size_t(xx) * 3;
                    row[p] = uint8_t(med(y, xx, 0));
                    row[p + 1] = uint8_t(med(y, xx, 1));
                    row[p + 2] = uint8_t(med(y, xx, 2));
                }
            }
            px = x_cur;
            prev_dx = dx;
            int a = 0, b = 0, c = 0;
            int hit = -1;
            if (ds.bit(p1.data(), p2.data(), 256)) {
                uint32_t hu = get_vli(ds, p1.data(), p2.data(), 260, 6, 5, merr);
                if (merr || int(hu) >= rcn) return 7;
                hit = int(hu);
                a = rcache[hit][0]; b = rcache[hit][1]; c = rcache[hit][2];
            } else {
                int vals[3]{};
                for (int ch = 0; ch < 3; ++ch) {
                    int rbase = 512 + ch * 64;
                    if (ds.bit(p1.data(), p2.data(), rbase)) {
                        bool neg = ds.bit(p1.data(), p2.data(), rbase + 1) != 0;
                        uint32_t m0 = get_vli(ds, p1.data(), p2.data(), rbase + 2, 8, 9, merr);
                        if (merr || m0 >= 255u) return 9;
                        int mag = int(m0) + 1;
                        vals[ch] = neg ? -mag : mag;
                    }
                }
                a = vals[0]; b = vals[1]; c = vals[2];
            }
            int pos = hit >= 0 ? hit : (rcn < 16 ? rcn++ : 15);
            for (int j = pos; j > 0; --j) {
                rcache[j][0] = rcache[j - 1][0]; rcache[j][1] = rcache[j - 1][1]; rcache[j][2] = rcache[j - 1][2];
            }
            rcache[0][0] = a; rcache[0][1] = b; rcache[0][2] = c;
            const size_t p = size_t(x_cur) * 3;
            int gv = (med(y, x_cur, 1) + a) & 255;
            int rv = (med(y, x_cur, 0) + a + b) & 255;
            int bv = (med(y, x_cur, 2) + a + c) & 255;
            row[p] = uint8_t(rv);
            row[p + 1] = uint8_t(gv);
            row[p + 2] = uint8_t(bv);
        }
        if (px + 1 < W) {
            for (int xx = px + 1; xx < W; ++xx) {
                const size_t p = size_t(xx) * 3;
                row[p] = uint8_t(med(y, xx, 0));
                row[p + 1] = uint8_t(med(y, xx, 1));
                row[p + 2] = uint8_t(med(y, xx, 2));
            }
        }
    }
    return 0;
}

} // namespace

int decode(const uint8_t* body, size_t blen, int H, int W, std::vector<uint8_t>& rgb) {
    if (blen < 3) return 1;
    const uint8_t submode = body[2];
    if (submode == 0) {
        const int npal = int(uint16_t(body[0]) | (uint16_t(body[1]) << 8)) + 1;
        if (npal != 2) return 2;
        return dec_two(body, blen, H, W, rgb);
    }
    if (submode == 1) return dec_palette(body, blen, H, W, rgb);
    if (submode == 2) return dec_true_colour(body, blen, H, W, rgb);
    return 2;
}

} // namespace codec_ll::screen
