#pragma once
// PNG pixel data for the command line tool. The rows are cut into strips of a fixed size; each strip is filtered and
// compressed on its own and becomes one IDAT chunk, so all CPU cores can work and the file does not depend on their number.
#include "codec_thread.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <system_error>
#include <vector>

namespace png {
using Bytes = std::vector<uint8_t>;

// ---------------------------------------------------------------------------------------------------
// Checksums

inline uint32_t crc32(const uint8_t* p, size_t n) {
    static const auto T = [] {
        std::array<std::array<uint32_t, 256>, 8> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
            t[0][i] = c;
        }
        for (size_t s = 1; s < 8; ++s) for (size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 255];
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (; n >= 8; n -= 8, p += 8) {
        c ^= uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        c = T[7][c & 255] ^ T[6][(c >> 8) & 255] ^ T[5][(c >> 16) & 255] ^ T[4][c >> 24] ^ T[3][p[4]] ^ T[2][p[5]] ^ T[1][p[6]] ^ T[0][p[7]];
    }
    for (; n; --n, ++p) c = (c >> 8) ^ T[0][(c ^ *p) & 255];
    return ~c;
}

constexpr uint32_t ADLER_MOD = 65521;

inline uint32_t adler32(const uint8_t* p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        const size_t k = std::min<size_t>(n, 5552); // the most bytes before b can overflow
        for (size_t i = 0; i < k; ++i) { a += p[i]; b += a; }
        a %= ADLER_MOD;
        b %= ADLER_MOD;
        p += k;
        n -= k;
    }
    return b << 16 | a;
}

// Checksum of two pieces put together, the second one n2 bytes long
inline uint32_t adler32_join(uint32_t x, uint32_t y, size_t n2) {
    const uint64_t a1 = x & 0xFFFF, b1 = x >> 16, a2 = y & 0xFFFF, b2 = y >> 16, n = n2 % ADLER_MOD;
    const uint64_t a = (a1 + a2 + ADLER_MOD - 1) % ADLER_MOD;
    const uint64_t b = (b1 + b2 + n * (a1 + ADLER_MOD - 1)) % ADLER_MOD;
    return uint32_t(b << 16 | a);
}

inline void put_be32(Bytes& f, uint32_t v) { for (int s = 24; s >= 0; s -= 8) f.push_back(uint8_t(v >> s)); }

inline void put_chunk(Bytes& f, const char* name, const Bytes& data) {
    put_be32(f, uint32_t(data.size()));
    const size_t at = f.size();
    f.insert(f.end(), name, name + 4);
    f.insert(f.end(), data.begin(), data.end());
    put_be32(f, crc32(f.data() + at, f.size() - at));
}

// ---------------------------------------------------------------------------------------------------
// Deflate (RFC 1951)

struct BitWriter {
    Bytes& out;
    uint64_t acc = 0;
    int n = 0;
    void put(uint32_t v, int bits) { // up to 32 bits
        acc |= uint64_t(v) << n;
        n += bits;
        if (n >= 32) {
            const uint8_t b[4] = {uint8_t(acc), uint8_t(acc >> 8), uint8_t(acc >> 16), uint8_t(acc >> 24)};
            out.insert(out.end(), b, b + 4);
            acc >>= 32;
            n -= 32;
        }
    }
    void align() {
        for (; n > 0; n -= 8, acc >>= 8) out.push_back(uint8_t(acc));
        acc = 0;
        n = 0;
    }
};

struct Code { uint16_t bits; uint8_t len; };

// Huffman code lengths of at most max_len bits, and the codes with their bits reversed as Deflate wants them
template <size_t N>
void make_codes(const std::array<uint32_t, N>& freq, int max_len, std::array<Code, N>& code) {
    std::array<uint16_t, N> sym;
    int n = 0;
    for (size_t i = 0; i < N; ++i) { code[i] = {0, 0}; if (freq[i]) sym[size_t(n++)] = uint16_t(i); }
    if (n < 2) { // some decoders refuse a code with fewer than two symbols
        const size_t a = n ? sym[0] : 0, b = a ? 0 : 1;
        code[a].len = code[b].len = 1;
    } else {
        std::stable_sort(sym.begin(), sym.begin() + n, [&](int a, int b) { return freq[size_t(a)] < freq[size_t(b)]; });
        // Two queues: the sorted symbols (0..n-1) and the joined nodes (n..2n-2), which appear in rising order.
        std::array<uint32_t, 2 * N> w;
        std::array<uint16_t, 2 * N> parent;
        for (int i = 0; i < n; ++i) w[size_t(i)] = freq[sym[size_t(i)]];
        int leaf = 0, node = n;
        for (int k = n; k < 2 * n - 1; ++k) {
            uint32_t sum = 0;
            for (int j = 0; j < 2; ++j) {
                const int pick = leaf < n && (node >= k || w[size_t(leaf)] <= w[size_t(node)]) ? leaf++ : node++;
                sum += w[size_t(pick)];
                parent[size_t(pick)] = uint16_t(k);
            }
            w[size_t(k)] = sum;
        }
        std::array<uint16_t, 2 * N> depth;
        std::array<int, 64> count{};
        depth[size_t(2 * n - 2)] = 0;
        for (int i = 2 * n - 3; i >= 0; --i) {
            depth[size_t(i)] = uint16_t(depth[parent[size_t(i)]] + 1);
            if (i < n) ++count[size_t(std::min<int>(depth[size_t(i)], max_len))];
        }
        // Codes that were cut to max_len take too much room: lengthen shorter ones until everything fits.
        int64_t room = 0;
        for (int l = 1; l <= max_len; ++l) room += int64_t(count[size_t(l)]) << (max_len - l);
        for (; room > int64_t(1) << max_len; --room) {
            --count[size_t(max_len)];
            int l = max_len - 1;
            while (!count[size_t(l)]) --l;
            --count[size_t(l)];
            count[size_t(l + 1)] += 2;
        }
        int at = 0;
        for (int l = max_len; l > 0; --l) for (int k = 0; k < count[size_t(l)]; ++k) code[sym[size_t(at++)]].len = uint8_t(l);
    }
    std::array<uint32_t, 17> next{}, of_len{};
    for (const Code& c : code) if (c.len) ++of_len[c.len];
    for (size_t l = 1; l < 17; ++l) next[l] = (next[l - 1] + of_len[l - 1]) << 1;
    for (Code& c : code) {
        if (!c.len) continue;
        uint32_t v = next[c.len]++, r = 0;
        for (int k = 0; k < c.len; ++k, v >>= 1) r = r << 1 | (v & 1);
        c.bits = uint16_t(r);
    }
}

struct Tables {
    // length 3..258 -> symbol 257..285, distance 1..32768 -> symbol 0..29
    std::array<uint8_t, 259> len_sym{};
    std::array<uint8_t, 512> dist_sym{};
    std::array<uint16_t, 29> len_base{};
    std::array<uint16_t, 30> dist_base{};
    std::array<uint8_t, 29> len_extra{};
    std::array<uint8_t, 30> dist_extra{};
    std::array<Code, 288> fixed_lit{};
    std::array<Code, 30> fixed_dist{};
    Tables() {
        int v = 3;
        for (int s = 0; s < 28; ++s) {
            const int e = s < 8 ? 0 : s / 4 - 1;
            len_base[size_t(s)] = uint16_t(v);
            len_extra[size_t(s)] = uint8_t(e);
            for (int k = 0; k < 1 << e && v < 259; ++k) len_sym[size_t(v++)] = uint8_t(s);
        }
        len_base[28] = 258;
        len_sym[258] = 28;
        v = 1;
        for (int s = 0; s < 30; ++s) {
            const int e = s < 4 ? 0 : s / 2 - 1;
            dist_base[size_t(s)] = uint16_t(v);
            dist_extra[size_t(s)] = uint8_t(e);
            for (int k = 0; k < 1 << e; ++k, ++v) dist_sym[slot(v)] = uint8_t(s);
        }
        auto reversed = [](int c, int bits) { int r = 0; for (int k = 0; k < bits; ++k, c >>= 1) r = r << 1 | (c & 1); return uint16_t(r); };
        for (int i = 0; i < 288; ++i) {
            const int l = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
            fixed_lit[size_t(i)] = {reversed(i < 144 ? 48 + i : i < 256 ? 400 + i - 144 : i < 280 ? i - 256 : 192 + i - 280, l), uint8_t(l)};
        }
        for (int i = 0; i < 30; ++i) fixed_dist[size_t(i)] = {reversed(i, 5), 5};
    }
    static size_t slot(int d) { return d <= 256 ? size_t(d - 1) : 256 + (size_t(d - 1) >> 7); }
};
inline const Tables& tables() { static const Tables t; return t; }

class Deflater {
    static constexpr int HASH_BITS = 15, WINDOW = 32768, MAX_MATCH = 258, BLOCK = 32768;
    static constexpr int CHAIN = 16, NICE = 96, LAZY = 24, FAR = 2048;
    static constexpr int TRIAL = 8192, SKIP = 16, GAIN = 10, ZEROS = 2;
    std::vector<int32_t> head = std::vector<int32_t>(size_t(1) << HASH_BITS), prev = std::vector<int32_t>(WINDOW);
    std::vector<uint32_t> sym; // literal, or length << 16 | distance
    std::array<uint32_t, 286> lit_freq{};
    std::array<uint32_t, 30> dist_freq{};

    static uint32_t load32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
    static size_t hash(uint32_t v) { return (v * 2654435761u) >> (32 - HASH_BITS); }

    static int match_length(const uint8_t* a, const uint8_t* b, int limit) {
        int n = 0;
        while (n + 8 <= limit && !std::memcmp(a + n, b + n, 8)) n += 8;
        while (n < limit && a[n] == b[n]) ++n;
        return n;
    }

    void insert(const uint8_t* d, int i) {
        int32_t& h = head[hash(load32(d + i))];
        prev[size_t(i & (WINDOW - 1))] = h;
        h = i;
    }

    // Longest earlier match for position i that is longer than best
    int find(const uint8_t* d, int i, int end, int best, int& dist) const {
        const int limit = std::min(MAX_MATCH, end - i);
        const uint32_t v = load32(d + i);
        int found = 0;
        int32_t p = head[hash(v)];
        for (int k = 0; k < CHAIN && p >= 0 && i - p <= WINDOW && best < limit; ++k) {
            if (d[p + best] == d[i + best] && load32(d + p) == v) {
                const int n = match_length(d + p, d + i, limit);
                // a short match far away costs more bits than the bytes themselves
                if (n > best && (n > 5 || i - p <= FAR)) {
                    best = found = n;
                    dist = i - p;
                    if (n >= NICE) break;
                }
            }
            const int32_t q = prev[size_t(p & (WINDOW - 1))];
            if (q >= p) break;
            p = q;
        }
        return found;
    }

    void stored(BitWriter& bw, const uint8_t* d, size_t n, bool last) {
        do {
            const size_t k = std::min<size_t>(n, 65535);
            bw.put(last && k == n, 3);
            bw.align();
            for (size_t v : {k, ~k}) { bw.out.push_back(uint8_t(v)); bw.out.push_back(uint8_t(v >> 8)); }
            bw.out.insert(bw.out.end(), d, d + k);
            d += k;
            n -= k;
        } while (n);
    }

    // Size in bits of d[0..n) without a search for repeats
    static uint64_t plain_bits(const uint8_t* d, size_t n) {
        std::array<uint32_t, 256> freq{};
        for (size_t i = 0; i < n; ++i) ++freq[d[i]];
        std::array<Code, 256> code;
        make_codes(freq, 15, code);
        uint64_t bits = 0;
        for (size_t s = 0; s < 256; ++s) bits += uint64_t(freq[s]) * code[s].len;
        return bits;
    }

    // Writes the collected symbols, which stand for d[0..n), and returns their size in bits.
    uint64_t block(BitWriter& bw, const uint8_t* d, size_t n, bool last) {
        const Tables& T = tables();
        lit_freq[256] = 1;
        std::array<Code, 286> lit;
        std::array<Code, 30> dist;
        make_codes(lit_freq, 15, lit);
        make_codes(dist_freq, 15, dist);
        size_t nl = 286, nd = 30;
        while (nl > 257 && !lit[nl - 1].len) --nl;
        while (nd > 1 && !dist[nd - 1].len) --nd;

        // The code lengths themselves, with runs shortened: symbol | extra value << 8
        std::array<uint8_t, 316> lens;
        for (size_t i = 0; i < nl; ++i) lens[i] = lit[i].len;
        for (size_t i = 0; i < nd; ++i) lens[nl + i] = dist[i].len;
        std::array<uint16_t, 316> run;
        std::array<uint32_t, 19> cl_freq{};
        size_t nr = 0;
        auto add = [&](size_t s, size_t extra) { run[nr++] = uint16_t(s | extra << 8); ++cl_freq[s]; };
        for (size_t i = 0; i < nl + nd;) {
            size_t k = 1;
            while (i + k < nl + nd && lens[i + k] == lens[i]) ++k;
            i += k;
            const size_t v = lens[i - 1];
            if (v) { add(v, 0); --k; }
            while (k >= 3) {
                const size_t m = std::min<size_t>(k, v ? 6 : 138);
                add(v ? 16 : m < 11 ? 17 : 18, m - (!v && m >= 11 ? 11 : 3));
                k -= m;
            }
            for (; k; --k) add(v, 0);
        }
        std::array<Code, 19> cl;
        make_codes(cl_freq, 7, cl);
        static constexpr uint8_t ORDER[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        static constexpr uint8_t CL_EXTRA[19] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7};
        size_t nc = 19;
        while (nc > 4 && !cl[ORDER[nc - 1]].len) --nc;

        uint64_t dyn = 14 + 3 * nc, fix = 0;
        for (size_t s = 0; s < 19; ++s) dyn += uint64_t(cl_freq[s]) * size_t(cl[s].len + CL_EXTRA[s]);
        for (size_t s = 0; s < 286; ++s) { dyn += uint64_t(lit_freq[s]) * lit[s].len; fix += uint64_t(lit_freq[s]) * T.fixed_lit[s].len; }
        for (size_t s = 0; s < 30; ++s) { dyn += uint64_t(dist_freq[s]) * dist[s].len; fix += uint64_t(dist_freq[s]) * 5; }
        uint64_t extra = 0;
        for (size_t s = 0; s < 29; ++s) extra += uint64_t(lit_freq[257 + s]) * T.len_extra[s];
        for (size_t s = 0; s < 30; ++s) extra += uint64_t(dist_freq[s]) * T.dist_extra[s];

        const uint64_t bits = std::min(dyn, fix) + extra;
        if (bits > (n + 5 * (n / 65535 + 1)) * 8) {
            stored(bw, d, n, last);
        } else {
            const bool dynamic = dyn < fix;
            bw.put(uint32_t(last) | (dynamic ? 4 : 2), 3);
            if (dynamic) {
                bw.put(uint32_t((nl - 257) | (nd - 1) << 5 | (nc - 4) << 10), 14);
                for (size_t i = 0; i < nc; ++i) bw.put(cl[ORDER[i]].len, 3);
                for (size_t i = 0; i < nr; ++i) {
                    const size_t s = run[i] & 255;
                    bw.put(cl[s].bits, cl[s].len);
                    if (CL_EXTRA[s]) bw.put(run[i] >> 8, CL_EXTRA[s]);
                }
            }
            const Code* L = dynamic ? lit.data() : T.fixed_lit.data();
            const Code* D = dynamic ? dist.data() : T.fixed_dist.data();
            for (uint32_t v : sym) {
                if (v < 256) { bw.put(L[v].bits, L[v].len); continue; }
                const uint32_t len = v >> 16, dd = v & 0xFFFF;
                const size_t ls = T.len_sym[len], ds = T.dist_sym[Tables::slot(int(dd))];
                bw.put(L[257 + ls].bits | (len - T.len_base[ls]) << L[257 + ls].len, L[257 + ls].len + T.len_extra[ls]);
                bw.put(D[ds].bits | (dd - T.dist_base[ds]) << D[ds].len, D[ds].len + T.dist_extra[ds]);
            }
            bw.put(L[256].bits, L[256].len);
        }
        sym.clear();
        lit_freq.fill(0);
        dist_freq.fill(0);
        return bits;
    }

public:
    // Appends d[0..n) as Deflate blocks that end on a whole byte. n must be below 2^31.
    void run(const uint8_t* d, size_t size, bool last, Bytes& out) {
        const Tables& T = tables();
        const int n = int(size), stop = n - 4; // the last position with 4 bytes to look up
        BitWriter bw{out};
        std::fill(head.begin(), head.end(), -1);
        sym.reserve(BLOCK + 1);
        int i = 0, from = 0, misses = 0, plain = 0;
        bool useful = false; // the search saved enough in the last block
        auto literal = [&](int p) { sym.push_back(d[p]); ++lit_freq[d[p]]; };
        while (i < n) {
            // Searching for repeats takes most of the time and saves little in photos. Where a short trial saves too
            // little, the next blocks are coded without a search, unless they are mostly zeros (flat areas).
            if (plain && i == from) {
                const int end = std::min(n, i + BLOCK / 2);
                --plain;
                if (std::count(d + i, d + end, uint8_t(0)) * ZEROS < end - i) {
                    for (; i < end; ++i) literal(i);
                    block(bw, d + from, size_t(i - from), last && i == n);
                    from = i;
                    continue;
                }
                plain = 0;
            }
            int dist = 0, len = 0;
            if (i <= stop) {
                len = find(d, i, n, 3, dist);
                insert(d, i);
            }
            if (!len) {
                literal(i++);
                // Noise: look only at some of the positions until something matches again.
                for (int skip = std::min(++misses >> 5, 6); skip > 0 && i < n; --skip) literal(i++);
            } else {
                misses = 0;
                if (len < LAZY && i + 1 <= stop) { // a longer match may start at the next byte
                    int dist2 = 0;
                    if (const int len2 = find(d, i + 1, n, len, dist2)) {
                        literal(i++);
                        insert(d, i);
                        len = len2;
                        dist = dist2;
                    }
                }
                sym.push_back(uint32_t(len) << 16 | uint32_t(dist));
                ++lit_freq[size_t(257 + T.len_sym[size_t(len)])];
                ++dist_freq[T.dist_sym[Tables::slot(dist)]];
                const int end = i + len, step = len > 64 ? 8 : 1;
                for (int k = i + 1; k < end && k <= stop; k += step) insert(d, k);
                i = end;
            }
            if (sym.size() >= size_t(useful ? BLOCK - 8 : TRIAL)) {
                const size_t bytes = size_t(i - from);
                const uint64_t bits = block(bw, d + from, bytes, last && i == n);
                useful = bits * 100 < plain_bits(d + from, bytes) * (100 - GAIN);
                if (!useful) plain = SKIP;
                from = i;
            }
        }
        if (from < n || (last && n == 0)) block(bw, d + from, size_t(n - from), last);
        if (last) bw.align();
        else stored(bw, d, 0, false); // an empty block, only to end on a whole byte
    }
};

// A complete zlib stream, for metadata
inline Bytes zlib(const Bytes& raw) {
    Bytes z = {0x78, 0x5E};
    Deflater().run(raw.data(), raw.size(), true, z);
    put_be32(z, adler32(raw.data(), raw.size()));
    return z;
}

// ---------------------------------------------------------------------------------------------------
// Row filters. cur and prev need BPP zero bytes before the first pixel.

template <int BPP>
uint32_t filter_row(int type, const uint8_t* __restrict cur, const uint8_t* __restrict prev, uint8_t* __restrict out, int n) {
    if (type == 0) std::memcpy(out, cur, size_t(n));
    else if (type == 1) for (int i = 0; i < n; ++i) out[i] = uint8_t(cur[i] - cur[i - BPP]);
    else if (type == 2) for (int i = 0; i < n; ++i) out[i] = uint8_t(cur[i] - prev[i]);
    else if (type == 3) for (int i = 0; i < n; ++i) out[i] = uint8_t(cur[i] - ((cur[i - BPP] + prev[i]) >> 1));
    else for (int i = 0; i < n; ++i) {
        const int16_t a = cur[i - BPP], b = prev[i], c = prev[i - BPP];
        const int16_t da = int16_t(b - c), db = int16_t(a - c), dc = int16_t(da + db);
        const int16_t pa = int16_t(da < 0 ? -da : da), pb = int16_t(db < 0 ? -db : db), pc = int16_t(dc < 0 ? -dc : dc);
        const int16_t bc = pb <= pc ? b : c, pbc = pb <= pc ? pb : pc;
        out[i] = uint8_t(cur[i] - (pa <= pbc ? a : bc));
    }
    uint32_t cost = 0;
    for (int i = 0; i < n; ++i) cost += out[i] < 128 ? out[i] : uint8_t(-out[i]);
    return cost;
}

using FilterFn = uint32_t (*)(int, const uint8_t*, const uint8_t*, uint8_t*, int);
inline FilterFn filter_for(size_t bpp) {
    switch (bpp) {
        case 1: return filter_row<1>;
        case 2: return filter_row<2>;
        case 3: return filter_row<3>;
        case 4: return filter_row<4>;
        case 6: return filter_row<6>;
        default: return filter_row<8>;
    }
}

// Appends the IDAT chunks. load(y, dst) writes the bytes of row y in PNG order. bpp: bytes per pixel.
template <typename Load>
void put_image(Bytes& f, int width, int height, size_t bpp, const Load& load) {
    constexpr size_t STRIP = 512 * 1024, PAD = 8;
    const size_t row = size_t(width) * bpp;
    const int rows = int(std::max<size_t>(1, STRIP / (row + 1))), strips = (height + rows - 1) / rows;
    struct Strip { Bytes chunk; uint32_t adler; size_t size; };
    std::vector<Strip> done(static_cast<size_t>(strips));
    std::atomic<int> next{0};
    std::exception_ptr error;
    std::mutex lock;
    const FilterFn filter = filter_for(bpp);

    auto work = [&] {
        try {
            Deflater deflater;
            Bytes cur(PAD + row), prev(PAD + row), line(row), best(row), raw;
            for (int s; (s = next++) < strips;) {
                const int y0 = s * rows, y1 = std::min(height, y0 + rows);
                raw.clear();
                raw.reserve((row + 1) * size_t(y1 - y0));
                if (y0) load(y0 - 1, prev.data() + PAD);
                else std::fill(prev.begin(), prev.end(), uint8_t(0));
                for (int y = y0; y < y1; ++y) {
                    load(y, cur.data() + PAD);
                    uint64_t best_cost = UINT64_MAX;
                    int best_type = 0;
                    for (int t = 0; t < 5; ++t) {
                        const uint64_t cost = filter(t, cur.data() + PAD, prev.data() + PAD, line.data(), int(row));
                        if (cost < best_cost) { best_cost = cost; best_type = t; best.swap(line); }
                    }
                    raw.push_back(uint8_t(best_type));
                    raw.insert(raw.end(), best.begin(), best.end());
                    prev.swap(cur);
                }
                Strip& d = done[size_t(s)];
                if (s == 0) d.chunk = {0x78, 0x5E};
                deflater.run(raw.data(), raw.size(), s == strips - 1, d.chunk);
                d.adler = adler32(raw.data(), raw.size());
                d.size = raw.size();
            }
        } catch (...) {
            const std::lock_guard<std::mutex> hold(lock);
            error = std::current_exception();
            next = strips;
        }
    };
    const int workers = std::min(strips, int(std::max(1u, codec_rt::thread::hardware_concurrency())));
    std::vector<codec_rt::thread> pool;
    try {
        for (int k = 1; k < workers; ++k) pool.emplace_back(work);
    } catch (const std::system_error&) {} // fewer threads are fine
    work();
    for (auto& t : pool) t.join();
    if (error) std::rethrow_exception(error);

    uint32_t adler = 1;
    size_t total = f.size();
    for (const Strip& s : done) { adler = adler32_join(adler, s.adler, s.size); total += s.chunk.size() + 12; }
    put_be32(done.back().chunk, adler);
    f.reserve(total + 32);
    for (const Strip& s : done) put_chunk(f, "IDAT", s.chunk);
}
} // namespace png
