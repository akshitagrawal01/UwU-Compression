#include "codec_jpeg_ll.hpp"
#include "codec_jpeg_ctx.hpp"
#include "codec_thread.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <utility>

namespace codec_jpeg_ll {
namespace {

constexpr uint8_t MAGIC[4] = {'L', 'L', 'J', '4'};

inline void put_u32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t(v & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
    out.push_back(uint8_t((v >> 16) & 0xFF));
    out.push_back(uint8_t((v >> 24) & 0xFF));
}

inline uint32_t get_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void put_u16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(uint8_t(v & 0xFF));
    out.push_back(uint8_t((v >> 8) & 0xFF));
}

inline uint16_t get_u16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

// ============================================================================
// 1. 32-bit Binary Range Coder (12-bit adaptive probabilities [1..4095])
// ============================================================================
// Carry-safe range encoder: 64-bit low plus a cached byte and a run of pending 0xFF bytes.
struct SafeRCEnc {
    uint64_t low = 0;
    uint32_t range = 0xFFFFFFFFU;
    uint8_t cache = 0;
    uint64_t cache_size = 1;
    std::vector<uint8_t> out;

    inline void shift_low() {
        if (uint32_t(low) < 0xFF000000U || (low >> 32) != 0) {
            uint8_t temp = cache;
            do {
                out.push_back(uint8_t(temp + uint8_t(low >> 32)));
                temp = 0xFF;
            } while (--cache_size != 0);
            cache = uint8_t(uint32_t(low) >> 24);
        }
        ++cache_size;
        low = uint32_t(low) << 8;
    }

    inline void enc_bit(uint16_t& prob, int bit) {
        uint32_t p = prob;
        uint32_t bound = (range >> 12) * p;
        if (bit == 0) {
            range = bound;
            prob = uint16_t(p + ((4096U - p) >> 5));
        } else {
            low += bound;
            range -= bound;
            prob = uint16_t(p - (p >> 5));
        }
        while (range < (1U << 24)) {
            range <<= 8;
            shift_low();
        }
    }

    inline void enc_bypass(int bit) {
        uint32_t bound = range >> 1;
        if (bit == 0) {
            range = bound;
        } else {
            low += bound;
            range -= bound;
        }
        while (range < (1U << 24)) {
            range <<= 8;
            shift_low();
        }
    }

    inline void enc_bypass_bits(uint32_t v, int nbits) {
        for (int i = nbits - 1; i >= 0; --i) enc_bypass((v >> i) & 1);
    }

    void finish() {
        for (int i = 0; i < 5; ++i) shift_low();
    }
};

struct SafeRCDec {
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    uint32_t range = 0xFFFFFFFFU;
    uint32_t code = 0;
    size_t eof_reads = 0;

    inline uint8_t next_byte() {
        if (ptr < end) return *ptr++;
        if (++eof_reads > 32) throw std::runtime_error("LLJ4 range coder EOF overrun");
        return 0;
    }

    void init(const uint8_t* p, size_t n) {
        ptr = p;
        end = p + n;
        range = 0xFFFFFFFFU;
        code = 0;
        eof_reads = 0;
        next_byte(); // skip initial dummy cache=0 byte emitted by SafeRCEnc
        for (int i = 0; i < 4; ++i) code = (code << 8) | next_byte();
    }

    inline int dec_bit(uint16_t& prob) {
        uint32_t p = prob;
        uint32_t bound = (range >> 12) * p;
        int bit;
        if (code < bound) {
            bit = 0;
            range = bound;
            prob = uint16_t(p + ((4096U - p) >> 5));
        } else {
            bit = 1;
            code -= bound;
            range -= bound;
            prob = uint16_t(p - (p >> 5));
        }
        while (range < (1U << 24)) {
            range <<= 8;
            code = (code << 8) | next_byte();
        }
        return bit;
    }

    inline int dec_bypass() {
        uint32_t bound = range >> 1;
        int bit;
        if (code < bound) {
            bit = 0;
            range = bound;
        } else {
            bit = 1;
            code -= bound;
            range -= bound;
        }
        while (range < (1U << 24)) {
            range <<= 8;
            code = (code << 8) | next_byte();
        }
        return bit;
    }

    inline uint32_t dec_bypass_bits(int nbits) {
        uint32_t v = 0;
        for (int i = 0; i < nbits; ++i) v = (v << 1) | dec_bypass();
        return v;
    }
};

// ============================================================================
// 2. Fast Auxiliary Byte Compressor (handles EXIF/XML & 262KB zero-padding)
// Format appended to out: [u32 raw_len][u8 compressed_flag (0=raw, 1=RLE+RC)]
//   If flag==0: raw_len bytes
//   If flag==1: [u32 rc_len] + SafeRCEnc tokens:
//     RLE/Literal stream with order-1 byte context + long-RLE (>4 equal bytes)
// ============================================================================
void compress_aux(const uint8_t* data, uint32_t len, std::vector<uint8_t>& out) {
    put_u32(out, len);
    if (len == 0) return;
    if (len < 64) {
        out.push_back(0);
        out.insert(out.end(), data, data + len);
        return;
    }

    // Fast RLE + Order-1 arithmetic byte coder
    SafeRCEnc rc;
    rc.out.reserve(len / 2 + 64);
    uint16_t m_is_run[2];
    m_is_run[0] = m_is_run[1] = 2048;
    std::vector<uint16_t> m_byte(256 * 256, 2048); // 128 KB order-1 byte tree
    std::vector<uint16_t> m_runlen(32, 2048);

    auto enc_byte = [&](uint8_t prev, uint8_t val) {
        uint16_t* ctx_tree = &m_byte[size_t(prev) * 256];
        int node = 1;
        for (int b = 7; b >= 0; --b) {
            int bit = (val >> b) & 1;
            rc.enc_bit(ctx_tree[node], bit);
            node = (node << 1) | bit;
        }
    };

    uint8_t prev = 0;
    uint32_t i = 0;
    while (i < len) {
        // Count run length from i
        uint8_t cur = data[i];
        uint32_t r = 1;
        while (i + r < len && data[i + r] == cur && r < 1048575U) ++r;
        if (r >= 6) {
            rc.enc_bit(m_is_run[prev == 0 ? 1 : 0], 1);
            enc_byte(prev, cur);
            // Encode run length r - 6 via unary exp-golomb
            uint32_t rr = r - 6;
            int nb = 0;
            uint32_t t = rr + 1;
            while (t > 1) { t >>= 1; ++nb; }
            for (int k = 0; k < nb; ++k) rc.enc_bit(m_runlen[std::min(k, 31)], 1);
            rc.enc_bit(m_runlen[std::min(nb, 31)], 0);
            if (nb > 0) rc.enc_bypass_bits((rr + 1) & ((1U << nb) - 1U), nb);
            prev = cur;
            i += r;
        } else {
            rc.enc_bit(m_is_run[prev == 0 ? 1 : 0], 0);
            enc_byte(prev, cur);
            prev = cur;
            ++i;
        }
        if (rc.out.size() + 16 >= len) {
            // Incompressible fallback -> store raw
            out.push_back(0);
            out.insert(out.end(), data, data + len);
            return;
        }
    }
    rc.finish();
    if (rc.out.size() + 4 < len) {
        out.push_back(1);
        put_u32(out, uint32_t(rc.out.size()));
        out.insert(out.end(), rc.out.begin(), rc.out.end());
    } else {
        out.push_back(0);
        out.insert(out.end(), data, data + len);
    }
}

void decompress_aux(const uint8_t*& p, const uint8_t* end, std::vector<uint8_t>& out) {
    if (end - p < 4) throw std::runtime_error("LLJ4 truncated aux header");
    uint32_t raw_len = get_u32(p); p += 4;
    if (raw_len > MAX_JPG_BYTES) throw std::runtime_error("LLJ4 aux size out of range");
    out.clear();
    if (raw_len == 0) return;
    if (end - p < 1) throw std::runtime_error("LLJ4 truncated aux mode");
    uint8_t flag = *p++;
    if (flag == 0) {
        if (size_t(end - p) < raw_len) throw std::runtime_error("LLJ4 truncated raw aux");
        out.assign(p, p + raw_len);
        p += raw_len;
        return;
    }
    if (flag != 1 || end - p < 4) throw std::runtime_error("LLJ4 invalid aux mode");
    uint32_t rc_len = get_u32(p); p += 4;
    if (rc_len == 0) throw std::runtime_error("LLJ4 empty compressed aux");
    if (size_t(end - p) < rc_len) throw std::runtime_error("LLJ4 truncated compressed aux");

    SafeRCDec rc;
    rc.init(p, rc_len);
    p += rc_len;

    uint16_t m_is_run[2] = {2048, 2048};
    std::vector<uint16_t> m_byte(256 * 256, 2048);
    std::vector<uint16_t> m_runlen(32, 2048);
    auto dec_byte = [&](uint8_t prev) -> uint8_t {
        uint16_t* ctx_tree = &m_byte[size_t(prev) * 256];
        int node = 1;
        for (int b = 0; b < 8; ++b) {
            int bit = rc.dec_bit(ctx_tree[node]);
            node = (node << 1) | bit;
        }
        return uint8_t(node - 256);
    };

    out.reserve(std::min<size_t>(raw_len, size_t(1024) * 1024));
    uint8_t prev = 0;
    while (out.size() < raw_len) {
        int is_run = rc.dec_bit(m_is_run[prev == 0 ? 1 : 0]);
        if (!is_run) {
            uint8_t val = dec_byte(prev);
            out.push_back(val);
            prev = val;
        } else {
            uint8_t val = dec_byte(prev);
            int nb = 0;
            while (rc.dec_bit(m_runlen[std::min(nb, 31)]) == 1) {
                ++nb;
                if (nb > 22) throw std::runtime_error("LLJ4 invalid aux run length");
            }
            uint32_t rem = (nb > 0) ? rc.dec_bypass_bits(nb) : 0;
            uint32_t rr = ((1U << nb) | rem) - 1U;
            uint32_t r = rr + 6;
            if (out.size() + r > raw_len) throw std::runtime_error("LLJ4 aux run overrun");
            out.insert(out.end(), r, val);
            prev = val;
        }
    }
}

// ============================================================================
// 3. JPEG Baseline/Sequential Huffman & Marker Engine (ITU-T T.81)
// ============================================================================
struct HuffTable {
    bool valid = false;
    // Fast LUT for <=16-bit prefix: store maxcode/valptr/huffval + 10-bit quick cache
    int maxcode[17]{};
    int valptr[17]{};
    int mincode[17]{};
    uint8_t huffval[256]{};
    int num_syms = 0;
    // Quick 10-bit lookup: >=0 => (len << 8) | sym; -1 => fallback to 16-bit loop
    int16_t fast_lut[1024]{};
    // The next 11 bits of an AC scan: value, bits used (0: use decode_huff), zeros before it (64: end of block)
    static constexpr int AC_BITS = 11;
    struct Ac { int16_t value; uint8_t bits, run; };
    std::vector<Ac> ac_lut;

    // Exact inverse encoding table
    uint16_t enc_code[256]{};
    uint8_t enc_len[256]{};
    bool has_sym[256]{};

    bool build(const uint8_t bits[17], const uint8_t* vals, int nvals) {
        valid = false;
        if (nvals < 0 || nvals > 256) return false;
        num_syms = nvals;
        if (nvals > 0) std::memcpy(huffval, vals, size_t(nvals));
        std::fill(std::begin(fast_lut), std::end(fast_lut), int16_t(-1));
        std::memset(has_sym, 0, sizeof(has_sym));

        int p = 0;
        uint32_t code = 0;
        for (int l = 1; l <= 16; ++l) {
            if (bits[l] == 0) {
                maxcode[l] = -1;
            } else {
                if (p + bits[l] > nvals || code + bits[l] > (1U << l)) return false;
                valptr[l] = p;
                mincode[l] = int(code);
                for (int k = 0; k < bits[l]; ++k) {
                    uint8_t sym = vals[p + k];
                    enc_code[sym] = uint16_t(code);
                    enc_len[sym] = uint8_t(l);
                    has_sym[sym] = true;
                    if (l <= 10) {
                        int pad = 10 - l;
                        uint32_t base = code << pad;
                        uint32_t cnt = 1U << pad;
                        for (uint32_t x = 0; x < cnt; ++x) {
                            fast_lut[base + x] = int16_t((l << 8) | sym);
                        }
                    }
                    ++code;
                }
                p += bits[l];
                maxcode[l] = int(code - 1U);
            }
            code <<= 1;
        }
        valid = true;
        return true;
    }

    void build_ac_lut() {
        ac_lut.assign(size_t(1) << AC_BITS, Ac{});
        for (int w = 0; w < 1 << AC_BITS; ++w) {
            const int fast = fast_lut[w >> (AC_BITS - 10)];
            if (fast < 0) continue;
            const int l = fast >> 8, run = fast >> 4 & 15, size = fast & 15;
            if ((fast & 0xFF) == 0) ac_lut[size_t(w)] = {0, uint8_t(l), 64};
            if (size == 0 || size > 10 || l + size > AC_BITS) continue;
            const int v = w >> (AC_BITS - l - size) & ((1 << size) - 1);
            ac_lut[size_t(w)] = {int16_t(v < 1 << (size - 1) ? v - (1 << size) + 1 : v), uint8_t(l + size), uint8_t(run)};
        }
    }
};

constexpr uint64_t MAX_BLOCKS = 12000000; // 256 megapixels in three full planes

// All zero at first. The system clears the memory page by page on first use, so the threads share that work.
class Coefs {
    struct Free { void operator()(int16_t* p) const { std::free(p); } };
    std::unique_ptr<int16_t[], Free> p;
public:
    void clear_to(size_t blocks) {
        p.reset(static_cast<int16_t*>(std::calloc(std::max<size_t>(blocks, 1), 64 * sizeof(int16_t))));
        if (!p) throw std::bad_alloc();
    }
    int16_t* data() const { return p.get(); }
    int16_t& operator[](size_t i) const { return p[i]; }
};

struct CompInfo {
    uint8_t id = 0;
    uint8_t hs = 1;
    uint8_t vs = 1;
    uint8_t tq = 0;
    uint8_t td = 0;
    uint8_t ta = 0;
    int bw = 0; // block columns (mcu_w * hs)
    int bh = 0; // block rows (mcu_h * vs)
};

struct ParsedJpg {
    uint8_t sof_marker = 0;
    int H = 0, W = 0;
    int nf = 0;
    int max_hs = 1, max_vs = 1;
    int mcu_w = 0, mcu_h = 0;
    uint16_t restart_interval = 0;
    CompInfo comp[4]{};
    HuffTable dc_tab[4]{};
    HuffTable ac_tab[4]{};
    size_t ecs_start = 0;
    size_t ecs_end = 0;
    // Per component raster blocks [bh * bw * 64], zigzag order inside
    Coefs coefs[4];
};

struct JpgBitReader {
    const uint8_t* p = nullptr;
    const uint8_t* end = nullptr;
    const uint8_t* start = nullptr;
    uint64_t bitbuf = 0; // the lowest nbits bits are valid, higher ones are old
    int nbits = 0;
    bool hit_marker = false;
    int eof_zero_bytes = 0;
    size_t rst_pos = 0;

    void reset(const uint8_t* s, const uint8_t* e) {
        start = s;
        p = s;
        end = e;
        bitbuf = 0;
        nbits = 0;
        hit_marker = false;
        eof_zero_bytes = 0;
    }

    inline void fill(int need) {
        if (nbits <= 32 && end - p >= 4) { // four bytes at once if none is 0xFF
            const uint32_t w = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
            if (((w & ~(w + 0x01010101U)) & 0x80808080U) == 0) {
                bitbuf = bitbuf << 32 | w;
                nbits += 32;
                p += 4;
                return;
            }
        }
        while (nbits < need) {
            uint8_t b = 0;
            if (p < end) {
                b = *p++;
                if (b == 0xFF) {
                    if (p < end && *p == 0x00) {
                        ++p; // unstuff 0xFF 0x00 -> 0xFF
                    } else {
                        // Unexpected marker in entropy stream
                        --p;
                        hit_marker = true;
                        b = 0;
                        ++eof_zero_bytes;
                    }
                }
            } else {
                ++eof_zero_bytes;
            }
            bitbuf = (bitbuf << 8) | b;
            nbits += 8;
        }
    }

    inline int get_bits(int n) {
        if (n == 0) return 0;
        if (nbits < n) fill(n);
        int v = int((bitbuf >> (nbits - n)) & ((1U << n) - 1U));
        nbits -= n;
        return v;
    }

    inline int decode_huff(const HuffTable& ht) {
        if (nbits < 16) fill(16);
        uint32_t p10 = (bitbuf >> (nbits - 10)) & 0x3FFU;
        int16_t fast = ht.fast_lut[p10];
        if (fast >= 0) {
            int l = fast >> 8;
            nbits -= l;
            return fast & 0xFF;
        }
        int code = 0;
        for (int l = 1; l <= 16; ++l) {
            code = (code << 1) | get_bits(1);
            if (ht.maxcode[l] >= 0 && code <= ht.maxcode[l]) {
                int idx = ht.valptr[l] + (code - ht.mincode[l]);
                return ht.huffval[idx];
            }
        }
        return -1;
    }
};

// Writes JPEG data: 0x00 follows each 0xFF.
struct JpgBitWriter {
    std::vector<uint8_t> buf;
    size_t len = 0;
    uint64_t acc = 0; // the lowest nbits bits are not written yet
    int nbits = 0;

    void reserve(size_t n) { buf.resize(n); }
    inline void byte(uint8_t b) {
        if (len == buf.size()) buf.resize(len * 2 + 64);
        buf[len++] = b;
    }
    inline void stuffed(uint8_t b) {
        byte(b);
        if (b == 0xFF) byte(0x00);
    }
    // All bytes of [p, end); 16 more can be read
    void stuffed(const uint8_t* p, const uint8_t* e) {
        if (buf.size() < len + size_t(e - p) * 2 + 8) buf.resize(len * 3 / 2 + size_t(e - p) * 2 + 8);
        uint8_t* o = buf.data() + len;
        while (p < e) {
            const uint64_t w = codec_jpeg_ctx::load_be(p);
            if (e - p >= 8 && (w & ~(w + 0x0101010101010101ULL) & 0x8080808080808080ULL) == 0) { // surely no byte is 0xFF
                codec_jpeg_ctx::store_be(o, w);
                o += 8; p += 8;
                continue;
            }
            for (int i = 0; i < 8 && p < e; ++i) { *o++ = *p; if (*p++ == 0xFF) *o++ = 0x00; }
        }
        len = size_t(o - buf.data());
    }
    // n <= 32
    inline void put_bits(uint32_t val, int n) {
        acc = (acc << n) | (val & uint32_t((1ULL << n) - 1U));
        nbits += n;
        if (nbits < 32) return;
        nbits -= 32;
        const uint32_t w = uint32_t(acc >> nbits);
        if (((w & ~(w + 0x01010101U)) & 0x80808080U) == 0 && len + 4 <= buf.size()) { // no byte is 0xFF
            buf[len] = uint8_t(w >> 24); buf[len + 1] = uint8_t(w >> 16); buf[len + 2] = uint8_t(w >> 8); buf[len + 3] = uint8_t(w);
            len += 4;
        } else {
            for (int i = 24; i >= 0; i -= 8) stuffed(uint8_t(w >> i));
        }
    }
    // Writes all whole bytes; fewer than 8 bits stay.
    void drain() {
        while (nbits >= 8) {
            nbits -= 8;
            stuffed(uint8_t(acc >> nbits));
        }
    }
    void flush_pad(bool ones) {
        drain();
        if (nbits > 0) {
            const int pad = 8 - nbits;
            put_bits(ones ? (1U << pad) - 1U : 0U, pad);
            drain();
        }
    }
    std::vector<uint8_t> take() { buf.resize(len); return std::move(buf); }
};

// A string of bits without any stuffing, so that pieces can be shifted and joined. 16 spare bytes stay behind its end.
struct BitString {
    std::vector<uint8_t> buf;
    uint8_t* at = nullptr;
    uint64_t acc = 0; // the first nbits bits (from the top) are not in whole bytes yet
    int nbits = 0;

    size_t bits() const { return size_t(at - buf.data()) * 8 + size_t(nbits); }
    void room(size_t bytes) {
        const size_t len = at ? size_t(at - buf.data()) : 0;
        if (buf.size() < len + bytes + 16) buf.resize((buf.size() + bytes) * 3 / 2 + 16);
        at = buf.data() + len;
    }
    // Writes through a copy of the state, which the compiler can keep in registers. room() must have been called.
    struct Cursor {
        uint8_t* at;
        uint64_t acc;
        int nbits;
        // 1 <= n <= 32, no higher bits set in v
        inline void put(uint64_t v, int n) {
            acc |= v << (64 - n - nbits);
            nbits += n;
            codec_jpeg_ctx::store_be(at, acc);
            at += nbits >> 3;
            acc <<= nbits & 56;
            nbits &= 7;
        }
    };
    Cursor cursor() const { return {at, acc, nbits}; }
    void set(const Cursor& c) { at = c.at; acc = c.acc; nbits = c.nbits; }
};

inline int extend_sign(int v, int s) {
    if (s <= 0 || s > 15) return 0;
    int vt = 1 << (s - 1);
    return (v < vt) ? (v - ((1 << s) - 1)) : v;
}

inline int jpeg_cat(int v) {
    return v == 0 ? 0 : 32 - __builtin_clz(unsigned(std::abs(v)));
}

// Reads everything up to the picture data and finds its end.
bool parse_headers(const uint8_t* data, size_t len, ParsedJpg& jp) {
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t pos = 2;
    bool seen_sof = false;

    while (pos + 1 < len) {
        if (data[pos] != 0xFF) { ++pos; continue; }
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) break;
        uint8_t m = data[pos++];
        if (m == 0x00 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9) break; // EOI without SOS

        if (pos + 2 > len) return false;
        uint16_t L = (uint16_t(data[pos]) << 8) | data[pos + 1];
        if (L < 2 || pos + L > len) return false;
        const uint8_t* seg = data + pos + 2;
        size_t slen = L - 2;

        if (m == 0xC0 || m == 0xC1) {
            if (seen_sof || slen < 6) return false;
            int prec = seg[0];
            int H = (int(seg[1]) << 8) | seg[2];
            int W = (int(seg[3]) << 8) | seg[4];
            int nf = seg[5];
            if (prec != 8 || H <= 0 || W <= 0 || (nf != 1 && nf != 3)) return false;
            if (slen != size_t(6 + 3 * nf)) return false;
            jp.sof_marker = m;
            jp.H = H;
            jp.W = W;
            jp.nf = nf;
            jp.max_hs = 1; jp.max_vs = 1;
            for (int c = 0; c < nf; ++c) {
                uint8_t hv = seg[6 + 3 * c + 1];
                int hs = hv >> 4, vs = hv & 0xF;
                if (hs < 1 || hs > 4 || vs < 1 || vs > 4) return false;
                jp.comp[c].id = seg[6 + 3 * c];
                jp.comp[c].hs = uint8_t(hs);
                jp.comp[c].vs = uint8_t(vs);
                jp.comp[c].tq = seg[6 + 3 * c + 2];
                jp.max_hs = std::max(jp.max_hs, hs);
                jp.max_vs = std::max(jp.max_vs, vs);
            }
            jp.mcu_w = (W + 8 * jp.max_hs - 1) / (8 * jp.max_hs);
            jp.mcu_h = (H + 8 * jp.max_vs - 1) / (8 * jp.max_vs);
            uint64_t total_blks = 0;
            for (int c = 0; c < nf; ++c) {
                jp.comp[c].bw = jp.mcu_w * jp.comp[c].hs;
                jp.comp[c].bh = jp.mcu_h * jp.comp[c].vs;
                total_blks += uint64_t(jp.comp[c].bw) * jp.comp[c].bh;
            }
            if (total_blks > MAX_BLOCKS) return false;
            seen_sof = true;
        } else if (m == 0xC2 || (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xCC)) {
            jp.sof_marker = m;
            return false; // Progressive / lossless JPEG / arithmetic -> clean fallback
        } else if (m == 0xDD) {
            if (slen != 2) return false;
            jp.restart_interval = (uint16_t(seg[0]) << 8) | seg[1];
        } else if (m == 0xC4) {
            size_t off = 0;
            while (off < slen) {
                if (off + 17 > slen) return false;
                uint8_t info = seg[off++];
                int tc = info >> 4;
                int th = info & 0xF;
                if (tc > 1 || th > 3) return false;
                uint8_t bits[17]{};
                int nvals = 0;
                for (int l = 1; l <= 16; ++l) {
                    bits[l] = seg[off++];
                    nvals += bits[l];
                }
                if (nvals > 256 || off + nvals > slen) return false;
                if (tc == 0) {
                    if (!jp.dc_tab[th].build(bits, seg + off, nvals)) return false;
                } else {
                    if (!jp.ac_tab[th].build(bits, seg + off, nvals)) return false;
                }
                off += nvals;
            }
        } else if (m == 0xDA) {
            if (!seen_sof || slen < 4) return false;
            int ns = seg[0];
            if (ns != jp.nf || slen != size_t(4 + 2 * ns)) return false;
            for (int c = 0; c < ns; ++c) {
                uint8_t cid = seg[1 + 2 * c];
                if (cid != jp.comp[c].id) return false; // enforce natural order
                uint8_t tdta = seg[1 + 2 * c + 1];
                int td = tdta >> 4, ta = tdta & 0xF;
                if (td > 3 || ta > 3 || !jp.dc_tab[td].valid || !jp.ac_tab[ta].valid) return false;
                jp.comp[c].td = uint8_t(td);
                jp.comp[c].ta = uint8_t(ta);
            }
            uint8_t ss = seg[1 + 2 * ns];
            uint8_t se = seg[1 + 2 * ns + 1];
            uint8_t ahal = seg[1 + 2 * ns + 2];
            if (ss != 0 || se != 63 || ahal != 0) return false;

            jp.ecs_start = pos + L;
            // Find end of ECS
            size_t cur = jp.ecs_start;
            while (cur + 1 < len) {
                const uint8_t* f = static_cast<const uint8_t*>(std::memchr(data + cur, 0xFF, len - cur));
                if (!f || size_t(f - data) + 1 >= len) { cur = len; break; }
                size_t fp = size_t(f - data);
                uint8_t nxt = data[fp + 1];
                if (nxt == 0x00 || (nxt >= 0xD0 && nxt <= 0xD7) || nxt == 0xFF) {
                    cur = fp + 2;
                    continue;
                }
                cur = fp;
                break;
            }
            if (cur >= len || data[cur] != 0xFF || cur + 1 >= len) return false;
            // Must terminate cleanly at EOI or valid marker
            jp.ecs_end = cur;
            break;
        }
        pos += L;
    }

    if (!seen_sof || jp.ecs_start == 0 || jp.ecs_end <= jp.ecs_start) return false;

    for (int c = 0; c < jp.nf; ++c) {
        jp.ac_tab[jp.comp[c].ta].build_ac_lut();
        jp.coefs[c].clear_to(size_t(jp.comp[c].bh) * size_t(jp.comp[c].bw));
    }
    return true;
}

// Decodes the picture data. row_done(n) is called when the first n MCU rows are complete; it returns false to stop.
template <class RowDone>
bool decode_picture(const uint8_t* data, ParsedJpg& jp, const RowDone& row_done) {
    JpgBitReader br;
    br.reset(data + jp.ecs_start, data + jp.ecs_end);
    int prev_dc[4] = {0, 0, 0, 0};
    int mcu_cnt = 0;
    int expected_rst = 0;

    for (int my = 0; my < jp.mcu_h; ++my) {
        for (int mx = 0; mx < jp.mcu_w; ++mx) {
            if (jp.restart_interval && mcu_cnt > 0 && (mcu_cnt % jp.restart_interval) == 0) {
                // Step back over whole bytes already buffered (undoing 0xFF 0x00 stuffing) to reach the RSTm marker.
                const uint8_t* exact_p = br.p;
                int bytes_left = (br.nbits >> 3) - br.eof_zero_bytes;
                if (bytes_left < 0) return false;
                while (bytes_left > 0) {
                    if (exact_p <= br.start) return false;
                    --exact_p;
                    if (exact_p > data + jp.ecs_start && exact_p[-1] == 0xFF && *exact_p == 0x00) --exact_p;
                    --bytes_left;
                }
                if (exact_p + 1 >= br.end || exact_p[0] != 0xFF || exact_p[1] != uint8_t(0xD0 + expected_rst)) {
                    return false;
                }
                br.reset(exact_p + 2, data + jp.ecs_end);
                expected_rst = (expected_rst + 1) & 7;
                std::memset(prev_dc, 0, sizeof(prev_dc));
            }

            for (int c = 0; c < jp.nf; ++c) {
                const auto& ci = jp.comp[c];
                const HuffTable& dct = jp.dc_tab[ci.td];
                const HuffTable& act = jp.ac_tab[ci.ta];
                for (int r = 0; r < ci.vs; ++r) {
                    int by = my * ci.vs + r;
                    for (int cc = 0; cc < ci.hs; ++cc) {
                        int bx = mx * ci.hs + cc;
                        int16_t* blk = jp.coefs[c].data() + (size_t(by) * ci.bw + bx) * 64;

                        int s = br.decode_huff(dct);
                        if (s < 0 || s > 11) return false;
                        int diff = extend_sign(br.get_bits(s), s);
                        int next_dc = prev_dc[c] + diff;
                        if (next_dc < -32768 || next_dc > 32767) return false;
                        prev_dc[c] = next_dc;
                        blk[0] = int16_t(prev_dc[c]);

                        for (int k = 1; k < 64;) {
                            if (br.nbits < 32) br.fill(32);
                            const HuffTable::Ac e = act.ac_lut[(br.bitbuf >> (br.nbits - HuffTable::AC_BITS)) & ((1U << HuffTable::AC_BITS) - 1)];
                            if (e.bits) [[likely]] {
                                br.nbits -= e.bits;
                                k += e.run;
                                if (k > 63) {
                                    if (e.run == 64) break;
                                    return false;
                                }
                                blk[k++] = e.value;
                                continue;
                            }
                            const int rs = br.decode_huff(act);
                            if (rs < 0) return false;
                            if (rs == 0x00) break;
                            if (rs == 0xF0) {
                                k += 16;
                                if (k >= 64) return false;
                                continue;
                            }
                            const int size = rs & 0xF;
                            k += rs >> 4;
                            if (size == 0 || size > 10 || k >= 64) return false;
                            blk[k++] = int16_t(extend_sign(br.get_bits(size), size));
                        }
                    }
                }
            }
            ++mcu_cnt;
        }
        if (br.eof_zero_bytes > 64 || !row_done(my + 1)) return false;
    }
    return true;
}

// Huffman codes with the value bits still to be added, for one component
struct BlockWriter {
    // code: with room for the value below it; bits: of both together
    struct Code { uint32_t code = 0; uint8_t bits = 1, ok = 0; }; // put() needs at least one bit
    Code dc[17], ac[256];
    void init(const HuffTable& d, const HuffTable& a) {
        for (int s = 0; s < 17; ++s) if (d.has_sym[s]) dc[s] = {uint32_t(d.enc_code[s]) << s, uint8_t(d.enc_len[s] + s), 1};
        for (int s = 0; s < 256; ++s) if (a.has_sym[s]) ac[s] = {uint32_t(a.enc_code[s]) << (s & 15), uint8_t(a.enc_len[s] + (s & 15)), 1};
    }
    // 0: the file's Huffman tables lack a needed symbol
    inline unsigned write(const int16_t* blk, int prev_dc, BitString::Cursor& out) const {
        const auto value = [](int v, int size) { return uint32_t(v - (v < 0)) & ((1U << size) - 1U); };
        const int diff = blk[0] - prev_dc, s = jpeg_cat(diff);
        unsigned ok = dc[s].ok;
        out.put(dc[s].code | value(diff, s), dc[s].bits);
        const uint64_t mask = codec_jpeg_ctx::nonzero_mask(blk) & ~1ULL;
        int last = 0;
        for (uint64_t nz = mask; nz; nz &= nz - 1) {
            const int k = std::countr_zero(nz), v = blk[k], size = jpeg_cat(v) & 15; // -32768 is the only value of size 16: it comes out wrong and is noticed
            int run = k - last - 1;
            last = k;
            for (; run >= 16; run -= 16) [[unlikely]] { ok &= ac[0xF0].ok; out.put(ac[0xF0].code, ac[0xF0].bits); }
            const Code c = ac[run << 4 | size];
            ok &= c.ok;
            out.put(c.code | value(v, size), c.bits);
        }
        if (last != 63) { ok &= ac[0].ok; out.put(ac[0].code, ac[0].bits); }
        return ok;
    }
};

// The coefficients from one MCU row on
struct Window {
    int16_t* coef[4]{};
    int mcu_row = 0;
};
Window whole_picture(const ParsedJpg& jp) {
    Window w;
    for (int c = 0; c < jp.nf; ++c) w.coef[c] = jp.coefs[c].data();
    return w;
}

// Huffman-codes the MCUs [from, to). prev_dc: of the blocks before them, updated.
bool write_mcus(const ParsedJpg& jp, const BlockWriter* codes, const Window& w, int64_t from, int64_t to, int* prev_dc, BitString& out) {
    unsigned ok = 1;
    int my = int(from / jp.mcu_w), mx = int(from % jp.mcu_w);
    for (int64_t i = from; i < to && ok; ++i) {
        out.room(size_t(jp.nf) * 16 * 256);
        BitString::Cursor at = out.cursor();
        for (int c = 0; c < jp.nf; ++c) {
            const CompInfo& ci = jp.comp[c];
            for (int r = 0; r < ci.vs; ++r) for (int cc = 0; cc < ci.hs; ++cc) {
                const int16_t* blk = w.coef[c] + (size_t((my - w.mcu_row) * ci.vs + r) * size_t(ci.bw) + size_t(mx * ci.hs + cc)) * 64;
                ok &= codes[c].write(blk, prev_dc[c], at);
                prev_dc[c] = blk[0];
            }
        }
        out.set(at);
        if (++mx == jp.mcu_w) { mx = 0; ++my; }
    }
    return ok != 0;
}

// Runs work(0) .. work(n - 1), on several threads if there are any.
int worker_count(int n) { return std::min(n, int(std::max(1U, codec_rt::thread::hardware_concurrency()))); }
template <class Work>
void parallel_for_workers(int n, const Work& work) { // work(i, number of the thread)
    std::vector<std::exception_ptr> errors(size_t(n), nullptr);
    std::atomic<int> next{0};
    const auto run = [&](int worker) {
        for (int i; (i = next++) < n;) {
            try { work(i, worker); } catch (...) { errors[size_t(i)] = std::current_exception(); }
        }
    };
    std::vector<codec_rt::thread> pool;
    for (int i = 1; i < worker_count(n); ++i) pool.emplace_back(run, i);
    run(0);
    for (auto& t : pool) t.join();
    for (const auto& e : errors) if (e) std::rethrow_exception(e);
}
template <class Work>
void parallel_for(int n, const Work& work) { parallel_for_workers(n, [&](int i, int) { work(i); }); }

// Joins the pieces, fills the last byte with ones and puts 0x00 after each 0xFF.
std::vector<uint8_t> join_bits(std::vector<BitString>& piece) {
    const int n = int(piece.size());
    std::vector<size_t> start(size_t(n) + 1, 0), out_at(size_t(n) + 1, 0);
    for (int i = 0; i < n; ++i) start[size_t(i) + 1] = start[size_t(i)] + piece[size_t(i)].bits();
    // Piece i makes the bytes that begin inside it; the last piece also makes the incomplete one. A byte can reach into later pieces.
    const auto first_byte = [&](int i) { return i == n ? (start[size_t(n)] + 7) / 8 : (start[size_t(i)] + 7) / 8; };
    const auto byte_at = [&](int i, size_t b) { // slow, for the ends of the pieces
        unsigned v = 0;
        for (size_t bit = b * 8; bit < b * 8 + 8; ++bit) {
            while (i < n && bit >= start[size_t(i) + 1]) ++i;
            const size_t o = i < n ? bit - start[size_t(i)] : 0;
            v = v * 2 + (i < n ? piece[size_t(i)].buf[o >> 3] >> (7 - (o & 7)) & 1U : 1U);
        }
        return uint8_t(v);
    };
    for (auto& p : piece) { p.room(16); codec_jpeg_ctx::store_be(p.at, p.acc); }
    std::vector<std::vector<uint8_t>> part(static_cast<size_t>(n));
    parallel_for(n, [&](int i) {
        const size_t b0 = first_byte(i), b1 = std::max(first_byte(i + 1), b0), whole = std::max(b0, start[size_t(i) + 1] / 8);
        std::vector<uint8_t>& o = part[size_t(i)];
        o.resize((b1 - b0) + (b1 - b0) / 32 + 64);
        size_t len = 0, b = b0;
        const int shift = int((b0 * 8 - start[size_t(i)]) & 7);
        const uint8_t* s = piece[size_t(i)].buf.data() + ((b0 * 8 - start[size_t(i)]) >> 3);
        while (b < b1) {
            if (o.size() < len + 64) o.resize(o.size() * 3 / 2 + 64);
            if (b + 8 <= whole) {
                const uint64_t w = codec_jpeg_ctx::load_be(s) << shift | uint64_t(s[8]) >> (8 - shift);
                if ((w & ~(w + 0x0101010101010101ULL) & 0x8080808080808080ULL) == 0) { // surely no byte is 0xFF
                    codec_jpeg_ctx::store_be(o.data() + len, w);
                    len += 8; b += 8; s += 8;
                    continue;
                }
                for (int j = 56; j >= 0; j -= 8) { const uint8_t v = uint8_t(w >> j); o[len++] = v; if (v == 0xFF) o[len++] = 0; }
                b += 8; s += 8;
                continue;
            }
            const uint8_t v = byte_at(i, b);
            o[len++] = v;
            if (v == 0xFF) o[len++] = 0;
            ++b; ++s;
        }
        o.resize(len);
    });
    for (int i = 0; i < n; ++i) out_at[size_t(i) + 1] = out_at[size_t(i)] + part[size_t(i)].size();
    std::vector<uint8_t> out(out_at[size_t(n)]);
    parallel_for(n, [&](int i) { std::copy(part[size_t(i)].begin(), part[size_t(i)].end(), out.begin() + ptrdiff_t(out_at[size_t(i)])); });
    return out;
}

// The picture data again. Without restart markers it is written band by band: Rebuild::band() can run as soon as the
// coefficients of a band are known, on any thread. Its first MCU waits for finish(), since it needs the band before.
class Rebuild {
    const ParsedJpg& jp;
    std::vector<int64_t> cut; // MCU rows
    std::vector<BitString> piece;
    std::vector<JpgBitWriter> parts; // with restart markers
    bool bands_restart = false;       // each band begins behind a restart marker
    BlockWriter codes[4];
    std::atomic<bool> ok{true};

    struct Ends { std::vector<int16_t> first; int last_dc[4]{}; }; // of a band: the blocks of its first MCU, its last DC values
    std::vector<Ends> ends;

public:
    Rebuild(const ParsedJpg& j, int bands) : jp(j), piece(static_cast<size_t>(bands)), ends(static_cast<size_t>(bands)) {
        for (int i = 0; i <= bands; ++i) cut.push_back(int64_t(jp.mcu_h) * i / bands);
        for (int c = 0; c < jp.nf; ++c) codes[c].init(jp.dc_tab[jp.comp[c].td], jp.ac_tab[jp.comp[c].ta]);
        if (!jp.restart_interval) return;
        bands_restart = true;
        for (int i = 0; i < bands; ++i) bands_restart = bands_restart && cut[size_t(i)] * jp.mcu_w % jp.restart_interval == 0;
        parts.resize(static_cast<size_t>(bands));
    }
    // Can the bands be written one by one, without the rest of the picture?
    bool separate() const { return !jp.restart_interval || bands_restart; }
    void band(int i, const Window& w) {
        if (jp.restart_interval) {
            const int64_t unit = jp.restart_interval;
            if (bands_restart) write_units(cut[size_t(i)] * jp.mcu_w / unit, (cut[size_t(i) + 1] * jp.mcu_w + unit - 1) / unit, parts[size_t(i)], w);
            return;
        }
        BitString& out = piece[size_t(i)];
        const int64_t from = cut[size_t(i)] * jp.mcu_w, to = cut[size_t(i) + 1] * jp.mcu_w;
        const size_t row = size_t(cut[size_t(i)] - w.mcu_row), end = size_t(cut[size_t(i) + 1] - w.mcu_row);
        Ends& e = ends[size_t(i)];
        int dc[4]{};
        for (int c = 0; c < jp.nf; ++c) {
            const CompInfo& ci = jp.comp[c];
            for (int y = 0; y < ci.vs; ++y) {
                const int16_t* first = w.coef[c] + (row * size_t(ci.vs) + size_t(y)) * size_t(ci.bw) * 64;
                e.first.insert(e.first.end(), first, first + ci.hs * 64);
            }
            dc[c] = e.first[e.first.size() - 64];
            e.last_dc[c] = w.coef[c][(end * size_t(ci.vs) * size_t(ci.bw) - 1) * 64];
        }
        out.room((jp.ecs_end - jp.ecs_start) / piece.size() * 5 / 4 + 1024);
        if (!write_mcus(jp, codes, w, from + 1, to, dc, out)) ok = false;
    }
    // Empty: the file's Huffman tables lack a needed symbol.
    std::vector<uint8_t> finish() {
        if (jp.restart_interval) return with_restarts();
        std::vector<BitString> all;
        for (size_t i = 0; i < piece.size(); ++i) {
            int dc[4]{};
            if (i) std::copy_n(ends[i - 1].last_dc, 4, dc);
            BitString first;
            first.room(size_t(jp.nf) * 16 * 256);
            BitString::Cursor at = first.cursor();
            const int16_t* blk = ends[i].first.data();
            for (int c = 0; c < jp.nf; ++c) for (int k = 0; k < jp.comp[c].hs * jp.comp[c].vs; ++k, blk += 64) {
                if (!codes[c].write(blk, dc[c], at)) ok = false;
                dc[c] = blk[0];
            }
            first.set(at);
            all.push_back(std::move(first));
            all.push_back(std::move(piece[i]));
        }
        if (!ok) return {};
        return join_bits(all);
    }

private:
    // Restart intervals [from, to), each with the marker before it
    void write_units(int64_t from, int64_t to, JpgBitWriter& o, const Window& w) {
        const int64_t total = int64_t(jp.mcu_w) * jp.mcu_h, unit = jp.restart_interval;
        o.reserve((jp.ecs_end - jp.ecs_start) / parts.size() * 5 / 4 + 65536);
        BitString s;
        for (int64_t u = from; u < to && ok; ++u) {
            int dc[4]{};
            s.room(0);
            s.set({s.buf.data(), 0, 0});
            if (!write_mcus(jp, codes, w, u * unit, std::min(total, (u + 1) * unit), dc, s)) ok = false;
            if (s.nbits) {
                BitString::Cursor c = s.cursor();
                c.put((1U << (8 - c.nbits)) - 1U, 8 - c.nbits);
                s.set(c);
            }
            if (u) { o.byte(0xFF); o.byte(uint8_t(0xD0 + ((u - 1) & 7))); }
            o.stuffed(s.buf.data(), s.at);
        }
    }
    std::vector<uint8_t> with_restarts() {
        const int n = int(parts.size());
        const int64_t units = (int64_t(jp.mcu_w) * jp.mcu_h + jp.restart_interval - 1) / jp.restart_interval;
        if (!bands_restart) parallel_for(n, [&](int i) { write_units(units * i / n, units * (i + 1) / n, parts[size_t(i)], whole_picture(jp)); });
        if (!ok) return {};
        std::vector<size_t> at(size_t(n) + 1, 0);
        for (int i = 0; i < n; ++i) at[size_t(i) + 1] = at[size_t(i)] + parts[size_t(i)].len;
        std::vector<uint8_t> out(at[size_t(n)]);
        parallel_for(n, [&](int i) { std::copy_n(parts[size_t(i)].buf.begin(), parts[size_t(i)].len, out.begin() + ptrdiff_t(at[size_t(i)])); });
        return out;
    }
};

// ============================================================================
// 4. DCT coefficients, see codec_jpeg_ctx.hpp
// ============================================================================
// Quantization tables of the header segments in d, zigzag order. The encoder and the decoder call this with the same bytes.
void read_quant_tables(const uint8_t* d, size_t n, uint16_t q[4][64]) {
    for (int t = 0; t < 4; ++t) std::fill(q[t], q[t] + 64, uint16_t(1));
    size_t p = 0;
    while (p + 4 <= n) {
        const uint8_t m = d[p + 1];
        if (d[p] != 0xFF || m == 0xFF || m == 0x00 || m == 0x01 || (m >= 0xD0 && m <= 0xD9)) { ++p; continue; }
        const size_t len = size_t(d[p + 2]) << 8 | d[p + 3], stop = std::min(n, p + 2 + len);
        if (m == 0xDB) {
            for (size_t o = p + 4; o < stop;) {
                const int t = d[o] & 3, bytes = (d[o] >> 4) ? 2 : 1;
                ++o;
                if (stop - o < size_t(64 * bytes)) break;
                for (int i = 0; i < 64; ++i, o += size_t(bytes)) q[t][i] = bytes == 2 ? uint16_t(d[o] << 8 | d[o + 1]) : d[o];
            }
        }
        p += 2 + std::max<size_t>(len, 2);
    }
}

// The picture is cut into bands of whole MCU rows that are coded independently, one thread each.
constexpr int MAX_BANDS = 16;
constexpr size_t BAND_BYTES = 150000;      // of the original JPEG
constexpr size_t SMALL_BAND_BYTES = 40000; // for up to four bands: costs about 1% but keeps four cores busy

int band_count(const ParsedJpg& jp) {
    const size_t n = jp.ecs_end - jp.ecs_start;
    return std::clamp(int(std::min<size_t>(MAX_BANDS, std::max(n / BAND_BYTES, std::min<size_t>(4, n / SMALL_BAND_BYTES)))), 1, jp.mcu_h);
}

struct BandPlanes {
    codec_jpeg_ctx::Plane planes[4];
    BandPlanes(const ParsedJpg& jp, const uint8_t* headers, size_t headers_len) {
        uint16_t q[4][64];
        read_quant_tables(headers, headers_len, q);
        for (int c = 0; c < jp.nf; ++c) {
            const CompInfo& ci = jp.comp[c];
            planes[c].bw = ci.bw; planes[c].bh = ci.bh; planes[c].hs = ci.hs; planes[c].vs = ci.vs;
            std::copy(q[ci.tq & 3], q[ci.tq & 3] + 64, planes[c].quant);
        }
    }
    template <class Coder>
    void code(const ParsedJpg& jp, const Window& w, Coder& rc, int i, int bands, std::vector<codec_jpeg_ctx::Row>& model) const {
        codec_jpeg_ctx::Plane p[4];
        int y0[4]{}, y1[4]{};
        for (int c = 0; c < jp.nf; ++c) {
            y0[c] = int(int64_t(jp.mcu_h) * i / bands) * jp.comp[c].vs;
            y1[c] = int(int64_t(jp.mcu_h) * (i + 1) / bands) * jp.comp[c].vs;
            p[c] = planes[c];
            p[c].coef = w.coef[c];
            p[c].first_row = w.mcu_row * jp.comp[c].vs;
        }
        codec_jpeg_ctx::BlockCoder<Coder>(rc, model).run(p, jp.nf, y0, y1);
    }
};

using Bands = std::vector<std::vector<uint8_t>>;

std::vector<uint8_t> encode_band(const ParsedJpg& jp, BandPlanes& planes, int i, int bands, std::vector<codec_jpeg_ctx::Row>& model) {
    codec_jpeg_ctx::Encoder rc((jp.ecs_end - jp.ecs_start) / size_t(bands));
    planes.code(jp, whole_picture(jp), rc, i, bands, model);
    rc.finish();
    return std::move(rc.out);
}

// [u8 bands] [u32 size] * bands, then the bands
void put_bands(const Bands& parts, std::vector<uint8_t>& out) {
    size_t total = 0;
    for (const auto& p : parts) total += p.size() + 4;
    out.reserve(out.size() + total + 1);
    out.push_back(uint8_t(parts.size()));
    for (const auto& p : parts) put_u32(out, uint32_t(p.size()));
    for (const auto& p : parts) out.insert(out.end(), p.begin(), p.end());
}

// Decodes all bands. With rebuild, only the bands at work are in memory, and it gets each of them on the same thread;
// otherwise everything goes to jp.coefs.
void decode_dct_stream(const uint8_t*& p, const uint8_t* end, const uint8_t* headers, size_t headers_len, ParsedJpg& jp, std::unique_ptr<Rebuild>* rebuild) {
    if (jp.nf != 1 && jp.nf != 3) throw std::runtime_error("LLJ4: bad number of components");
    if (p >= end) throw std::runtime_error("LLJ4: the data ends too early");
    const int bands = *p++;
    if (bands < 1 || bands > MAX_BANDS || bands > jp.mcu_h || end - p < bands * 4) throw std::runtime_error("LLJ4: bad band count");
    std::vector<std::pair<const uint8_t*, size_t>> parts;
    const uint8_t* at = p + bands * 4;
    for (int i = 0; i < bands; ++i, p += 4) {
        const uint32_t n = get_u32(p);
        if (n == 0 || n > size_t(end - at)) throw std::runtime_error("LLJ4: the data ends too early");
        parts.emplace_back(at, n);
        at += n;
    }
    p = at;
    for (int c = 0; c < jp.nf; ++c) if (jp.comp[c].bw <= 0 || jp.comp[c].bh <= 0) throw std::runtime_error("LLJ4: bad component size");
    if (rebuild) *rebuild = std::make_unique<Rebuild>(jp, bands);
    const bool separate = rebuild && (*rebuild)->separate();
    if (!separate) for (int c = 0; c < jp.nf; ++c) jp.coefs[c].clear_to(size_t(jp.comp[c].bh) * size_t(jp.comp[c].bw));
    const BandPlanes planes(jp, headers, headers_len);
    // Large bands first, so that all threads finish at about the same time
    std::vector<int> order(static_cast<size_t>(bands));
    for (int i = 0; i < bands; ++i) order[size_t(i)] = i;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return parts[size_t(a)].second > parts[size_t(b)].second; });
    struct Memory { Coefs coef[4]; std::vector<codec_jpeg_ctx::Row> model; };
    std::vector<Memory> memory(static_cast<size_t>(worker_count(bands)));
    parallel_for_workers(bands, [&](int n, int worker) {
        const int i = order[size_t(n)];
        Window w = whole_picture(jp);
        if (separate) {
            w.mcu_row = int(int64_t(jp.mcu_h) * i / bands);
            for (int c = 0; c < jp.nf; ++c) {
                Coefs& m = memory[size_t(worker)].coef[c];
                if (!m.data()) m.clear_to(size_t(jp.mcu_h / bands + 1) * size_t(jp.comp[c].vs) * size_t(jp.comp[c].bw));
                w.coef[c] = m.data();
            }
        }
        codec_jpeg_ctx::Decoder rc(parts[size_t(i)].first, parts[size_t(i)].second);
        planes.code(jp, w, rc, i, bands, memory[size_t(worker)].model);
        if (separate) (*rebuild)->band(i, w);
    });
}

// Decodes the picture data of a baseline file while other threads already code the finished bands.
// Returns false if the file is not a clean baseline JPEG. rebuilt: the picture data made from the coefficients.
bool code_while_reading(const uint8_t* data, ParsedJpg& jp, Bands& parts, std::vector<uint8_t>& rebuilt) {
    const int bands = band_count(jp);
    parts.assign(size_t(bands), {});
    BandPlanes planes(jp, data, jp.ecs_start);
    Rebuild rebuild(jp, bands);
    const Window whole = whole_picture(jp);
    std::mutex m;
    std::condition_variable cv;
    int next = 0, rows = 0;
    bool stop = false;
    std::exception_ptr error;
    const auto work = [&] {
        std::vector<codec_jpeg_ctx::Row> model;
        for (;;) {
            int i;
            {
                std::unique_lock<std::mutex> lock(m);
                if (stop || next == bands) return;
                i = next++;
                cv.wait(lock, [&] { return stop || rows >= int(int64_t(jp.mcu_h) * (i + 1) / bands); });
                if (stop) return;
            }
            try {
                parts[size_t(i)] = encode_band(jp, planes, i, bands, model);
                rebuild.band(i, whole);
            } catch (...) {
                const std::lock_guard<std::mutex> lock(m);
                error = std::current_exception();
                stop = true;
                cv.notify_all();
            }
        }
    };
    std::vector<codec_rt::thread> pool;
#if !defined(CODEC_NO_THREADS) // otherwise all bands are coded below, after reading
    for (int i = std::min(bands, int(std::max(1U, codec_rt::thread::hardware_concurrency()))); i > 1; --i) pool.emplace_back(work);
#endif
    bool ok = false;
    try {
        ok = decode_picture(data, jp, [&](int n) {
            const std::lock_guard<std::mutex> lock(m);
            const int before = rows;
            rows = n;
            for (int i = 0; i < bands; ++i) if (const int end = int(int64_t(jp.mcu_h) * (i + 1) / bands); before < end && end <= n) cv.notify_all();
            return !stop;
        });
    } catch (...) { error = std::current_exception(); }
    if (!ok) { const std::lock_guard<std::mutex> lock(m); stop = true; cv.notify_all(); }
    work();
    for (auto& t : pool) t.join();
    if (error) std::rethrow_exception(error);
    if (!ok) return false;
    rebuilt = rebuild.finish();
    return !rebuilt.empty();
}

// ============================================================================
// 5. Progressive JPEG (SOF2) Engine (ITU-T T.81 Annex G) — LLJ4 mode=2
// ============================================================================
constexpr size_t MAX_PROG_SCANS = 64;
constexpr size_t MAX_PROG_FIXES_PER_SCAN = 4096;
constexpr size_t MAX_PROG_FIXES_TOTAL = 8192;
constexpr size_t MAX_PROG_BREAKS = 65535;
constexpr int PROG_MAX_CORR_BITS = 1000;
constexpr int PROG_BE_FLUSH_THRESH = PROG_MAX_CORR_BITS - 64 + 1; // matches libjpeg jcphuff.c

inline int dc_arith_shift(int v, int al) {
    if (al <= 0) return v;
    if (v >= 0) return v >> al;
    uint32_t m = (1U << al) - 1U;
    return -int((uint32_t(-v) + m) >> al);
}

inline int ac_mag_shift(int v, int al) {
    if (al <= 0) return v;
    return (v < 0) ? -((-v) >> al) : (v >> al);
}

struct ProgScan {
    size_t pre_start = 0;
    size_t pre_end = 0;
    size_t ecs_start = 0;
    size_t ecs_end = 0;
    uint16_t restart_interval = 0;
    uint8_t ns = 0;
    uint8_t ss = 0;
    uint8_t se = 0;
    uint8_t ah = 0;
    uint8_t al = 0;
    uint8_t comp_idx[4]{};
    int dc_tab_idx[4]{-1, -1, -1, -1};
    int ac_tab_idx[4]{-1, -1, -1, -1};
    // Most programs end a run of empty blocks by the same rule. If a file does not, these are the blocks before which a run ended.
    bool own_breaks = false;
    std::vector<uint32_t> breaks;
};

struct ProgJpg {
    ParsedJpg base; // reuses H, W, nf, max_hs, max_vs, mcu_w, mcu_h, comp[], coefs[]
    std::vector<HuffTable> huff_pool;
    std::vector<ProgScan> scans;
    size_t tail_start = 0;
    uint8_t dc_min_al[4]{16, 16, 16, 16};
    uint8_t ac_min_al[4][64]{};

    ProgJpg() {
        std::fill(std::begin(dc_min_al), std::end(dc_min_al), uint8_t(16));
        std::memset(ac_min_al, 16, sizeof(ac_min_al));
    }
};

inline void comp_scan_dims(const ParsedJpg& jp, int c, int& scan_bw, int& scan_bh) {
    int cw = (jp.W * jp.comp[c].hs + jp.max_hs - 1) / jp.max_hs;
    int ch = (jp.H * jp.comp[c].vs + jp.max_vs - 1) / jp.max_vs;
    scan_bw = (cw + 7) / 8;
    scan_bh = (ch + 7) / 8;
}

bool align_to_rst(JpgBitReader& br, int expected_rst, const uint8_t*& out_next_start) {
    const uint8_t* exact_p = br.p;
    int bytes_left = (br.nbits >> 3) - br.eof_zero_bytes;
    if (bytes_left < 0) return false;
    while (bytes_left > 0) {
        if (exact_p <= br.start) return false;
        --exact_p;
        if (exact_p > br.start && exact_p[-1] == 0xFF && *exact_p == 0x00) --exact_p;
        --bytes_left;
    }
    if (exact_p + 1 >= br.end || exact_p[0] != 0xFF || exact_p[1] != uint8_t(0xD0 + expected_rst)) {
        return false;
    }
    out_next_start = exact_p + 2;
    return true;
}

bool parse_and_decode_prog_scan(const uint8_t* ecs_data, size_t ecs_len, ProgJpg& pj, ProgScan& sc) {
    const ParsedJpg& jp = pj.base;
    JpgBitReader br;
    br.reset(ecs_data, ecs_data + ecs_len);

    const bool is_dc = (sc.ss == 0);
    const bool is_first = (sc.ah == 0);
    const int al = sc.al;
    const int ah = sc.ah;
    const int p1 = 1 << al;
    const int m1 = -p1;
    const int ri = sc.restart_interval;

    int prev_dc[4] = {0, 0, 0, 0};
    int expected_rst = 0;
    int eobrun = 0;
    int mcu_cnt = 0;
    int run_end = -1; // the block after the last run, unless that run had the greatest length
    const auto note_run = [&](bool whole_block) {
        if (whole_block && run_end == mcu_cnt && sc.breaks.size() <= MAX_PROG_BREAKS) sc.breaks.push_back(uint32_t(mcu_cnt));
        run_end = eobrun == 0x7FFF ? -1 : mcu_cnt + eobrun;
    };

    auto handle_rst = [&]() -> bool {
        if (ri && mcu_cnt > 0 && (mcu_cnt % ri) == 0) {
            const uint8_t* next_p = nullptr;
            if (!align_to_rst(br, expected_rst, next_p)) return false;
            br.reset(next_p, ecs_data + ecs_len);
            expected_rst = (expected_rst + 1) & 7;
            std::memset(prev_dc, 0, sizeof(prev_dc));
            eobrun = 0;
            run_end = -1;
        }
        return true;
    };

    if (is_dc && sc.ns > 1) {
        // Interleaved DC scan
        for (int my = 0; my < jp.mcu_h; ++my) {
            for (int mx = 0; mx < jp.mcu_w; ++mx) {
                if (!handle_rst()) return false;
                for (int si = 0; si < sc.ns; ++si) {
                    int c = sc.comp_idx[si];
                    const auto& ci = jp.comp[c];
                    const HuffTable* dct = is_first ? &pj.huff_pool[sc.dc_tab_idx[si]] : nullptr;
                    for (int r = 0; r < ci.vs; ++r) {
                        int by = my * ci.vs + r;
                        for (int cc = 0; cc < ci.hs; ++cc) {
                            int bx = mx * ci.hs + cc;
                            int16_t* blk = pj.base.coefs[c].data() + (size_t(by) * ci.bw + bx) * 64;
                            if (is_first) {
                                int s = br.decode_huff(*dct);
                                if (s < 0 || s > 11 || br.eof_zero_bytes > 64) return false;
                                int diff = extend_sign(br.get_bits(s), s);
                                int next_dc = prev_dc[si] + diff;
                                if (next_dc < -32768 || next_dc > 32767) return false;
                                int64_t scaled = int64_t(next_dc) * int64_t(p1);
                                if (scaled < -32768 || scaled > 32767) return false;
                                prev_dc[si] = next_dc;
                                blk[0] = int16_t(scaled);
                            } else {
                                if (br.eof_zero_bytes > 64) return false;
                                if (br.get_bits(1)) {
                                    blk[0] = int16_t(uint16_t(blk[0]) | uint16_t(p1));
                                }
                            }
                        }
                    }
                }
                ++mcu_cnt;
            }
        }
        return true;
    }

    // Non-interleaved scan (ns == 1): DC or AC, first or refine
    if (sc.ns != 1) return false;
    int c = sc.comp_idx[0];
    int bw = jp.comp[c].bw;
    int scan_bw = 0, scan_bh = 0;
    comp_scan_dims(jp, c, scan_bw, scan_bh);
    if (scan_bw <= 0 || scan_bh <= 0 || scan_bw > jp.comp[c].bw || scan_bh > jp.comp[c].bh) return false;

    if (is_dc) {
        const HuffTable* dct = is_first ? &pj.huff_pool[sc.dc_tab_idx[0]] : nullptr;
        for (int by = 0; by < scan_bh; ++by) {
            for (int bx = 0; bx < scan_bw; ++bx) {
                if (!handle_rst()) return false;
                int16_t* blk = pj.base.coefs[c].data() + (size_t(by) * bw + bx) * 64;
                if (is_first) {
                    int s = br.decode_huff(*dct);
                    if (s < 0 || s > 11 || br.eof_zero_bytes > 64) return false;
                    int diff = extend_sign(br.get_bits(s), s);
                    int next_dc = prev_dc[0] + diff;
                    if (next_dc < -32768 || next_dc > 32767) return false;
                    int64_t scaled = int64_t(next_dc) * int64_t(p1);
                    if (scaled < -32768 || scaled > 32767) return false;
                    prev_dc[0] = next_dc;
                    blk[0] = int16_t(scaled);
                } else {
                    if (br.eof_zero_bytes > 64) return false;
                    if (br.get_bits(1)) {
                        blk[0] = int16_t(uint16_t(blk[0]) | uint16_t(p1));
                    }
                }
                ++mcu_cnt;
            }
        }
        return true;
    }

    // AC scan (1 <= ss <= se <= 63)
    const HuffTable& act = pj.huff_pool[sc.ac_tab_idx[0]];
    const int ss = sc.ss;
    const int se = sc.se;
    (void)ah;

    if (is_first) {
        for (int by = 0; by < scan_bh; ++by) {
            for (int bx = 0; bx < scan_bw; ++bx) {
                if (!handle_rst()) return false;
                if (eobrun > 0) {
                    --eobrun;
                } else {
                    int16_t* blk = pj.base.coefs[c].data() + (size_t(by) * bw + bx) * 64;
                    for (int k = ss; k <= se; ++k) {
                        int rs = br.decode_huff(act);
                        if (rs < 0 || br.eof_zero_bytes > 64) return false;
                        int r = rs >> 4;
                        int s = rs & 0xF;
                        if (s == 0) {
                            if (r == 15) {
                                k += 15; // loop increments +1 => +16
                                continue;
                            }
                            eobrun = 1 << r;
                            if (r > 0) eobrun += br.get_bits(r);
                            note_run(k == ss);
                            --eobrun;
                            break;
                        }
                        if (s > 10) return false;
                        k += r;
                        if (k > se) return false;
                        int v = extend_sign(br.get_bits(s), s);
                        int64_t scaled = int64_t(v) * int64_t(p1);
                        if (scaled < -32768 || scaled > 32767) return false;
                        blk[k] = int16_t(scaled);
                    }
                }
                ++mcu_cnt;
            }
        }
        return true;
    }

    // AC refinement scan (ah > 0, al == ah - 1)
    for (int by = 0; by < scan_bh; ++by) {
        for (int bx = 0; bx < scan_bw; ++bx) {
            if (!handle_rst()) return false;
            int16_t* blk = pj.base.coefs[c].data() + (size_t(by) * bw + bx) * 64;
            int k = ss;
            if (eobrun == 0) {
                for (; k <= se; ++k) {
                    int rs = br.decode_huff(act);
                    if (rs < 0 || br.eof_zero_bytes > 64) return false;
                    int r = rs >> 4;
                    int s = rs & 0xF;
                    int new_val = 0;
                    if (s != 0) {
                        if (s != 1) return false;
                        new_val = br.get_bits(1) ? p1 : m1;
                    } else {
                        if (r != 15) {
                            eobrun = 1 << r;
                            if (r > 0) eobrun += br.get_bits(r);
                            note_run(k == ss);
                            break;
                        }
                    }
                    do {
                        if (br.eof_zero_bytes > 64) return false;
                        int16_t* coef = &blk[k];
                        if (*coef != 0) {
                            if (br.get_bits(1)) {
                                if ((std::abs(int(*coef)) & p1) == 0) {
                                    int nv = (*coef >= 0) ? (int(*coef) + p1) : (int(*coef) + m1);
                                    if (nv < -32768 || nv > 32767) return false;
                                    *coef = int16_t(nv);
                                }
                            }
                        } else {
                            if (--r < 0) break;
                        }
                        ++k;
                    } while (k <= se);
                    if (s != 0) {
                        if (k > se) return false;
                        blk[k] = int16_t(new_val);
                    }
                }
            }
            if (eobrun > 0) {
                for (; k <= se; ++k) {
                    if (br.eof_zero_bytes > 64) return false;
                    int16_t* coef = &blk[k];
                    if (*coef != 0) {
                        if (br.get_bits(1)) {
                            if ((std::abs(int(*coef)) & p1) == 0) {
                                int nv = (*coef >= 0) ? (int(*coef) + p1) : (int(*coef) + m1);
                                if (nv < -32768 || nv > 32767) return false;
                                *coef = int16_t(nv);
                            }
                        }
                    }
                }
                --eobrun;
            }
            ++mcu_cnt;
        }
    }
    return true;
}

bool validate_prog_scan_header(ProgJpg& pj, const uint8_t* seg, size_t slen,
                               const int cur_dc_id[4], const int cur_ac_id[4],
                               uint16_t cur_ri, ProgScan& sc) {
    if (slen < 4) return false;
    int ns = seg[0];
    if (ns < 1 || ns > pj.base.nf || slen != size_t(4 + 2 * ns)) return false;

    uint8_t ss = seg[1 + 2 * ns];
    uint8_t se = seg[1 + 2 * ns + 1];
    uint8_t ahal = seg[1 + 2 * ns + 2];
    uint8_t ah = ahal >> 4;
    uint8_t al = ahal & 0xF;

    if (ss == 0) {
        if (se != 0 || ah > 13 || al > 13) return false;
        if (ah > 0 && al != ah - 1) return false;
    } else {
        if (ns != 1 || ss > se || se > 63 || ah > 10 || al > 10) return false;
        if (ah > 0 && al != ah - 1) return false;
    }

    sc.restart_interval = cur_ri;
    sc.ns = uint8_t(ns);
    sc.ss = ss;
    sc.se = se;
    sc.ah = ah;
    sc.al = al;

    uint8_t used_mask = 0;
    for (int i = 0; i < ns; ++i) {
        uint8_t cid = seg[1 + 2 * i];
        int found = -1;
        for (int c = 0; c < pj.base.nf; ++c) {
            if (pj.base.comp[c].id == cid) { found = c; break; }
        }
        if (found < 0 || (used_mask & (1U << found))) return false;
        used_mask |= uint8_t(1U << found);
        sc.comp_idx[i] = uint8_t(found);

        uint8_t tdta = seg[1 + 2 * i + 1];
        int td = tdta >> 4;
        int ta = tdta & 0xF;
        if (ss == 0) {
            if (ah == 0) {
                if (td > 3 || cur_dc_id[td] < 0) return false;
                sc.dc_tab_idx[i] = cur_dc_id[td];
            } else {
                sc.dc_tab_idx[i] = -1;
            }
            sc.ac_tab_idx[i] = -1;
            if (ah == 0) {
                if (pj.dc_min_al[found] != 16) return false;
            } else {
                if (pj.dc_min_al[found] != ah) return false;
            }
            pj.dc_min_al[found] = al;
        } else {
            if (ta > 3 || cur_ac_id[ta] < 0) return false;
            sc.dc_tab_idx[i] = -1;
            sc.ac_tab_idx[i] = cur_ac_id[ta];
            for (int k = ss; k <= se; ++k) {
                if (ah == 0) {
                    if (pj.ac_min_al[found][k] != 16) return false;
                } else {
                    if (pj.ac_min_al[found][k] != ah) return false;
                }
                pj.ac_min_al[found][k] = al;
            }
        }
    }
    return true;
}

bool parse_sof_segment(const uint8_t* seg, size_t slen, uint8_t marker, ParsedJpg& jp) {
    if (slen < 6) return false;
    int prec = seg[0];
    int H = (int(seg[1]) << 8) | seg[2];
    int W = (int(seg[3]) << 8) | seg[4];
    int nf = seg[5];
    if (prec != 8 || H <= 0 || W <= 0 || (nf != 1 && nf != 3)) return false;
    if (slen != size_t(6 + 3 * nf)) return false;
    jp.sof_marker = marker;
    jp.H = H;
    jp.W = W;
    jp.nf = nf;
    jp.max_hs = 1;
    jp.max_vs = 1;
    uint8_t seen_ids[256]{};
    for (int c = 0; c < nf; ++c) {
        uint8_t id = seg[6 + 3 * c];
        if (seen_ids[id]) return false;
        seen_ids[id] = 1;
        uint8_t hv = seg[6 + 3 * c + 1];
        int hs = hv >> 4, vs = hv & 0xF;
        if (hs < 1 || hs > 4 || vs < 1 || vs > 4) return false;
        jp.comp[c].id = id;
        jp.comp[c].hs = uint8_t(hs);
        jp.comp[c].vs = uint8_t(vs);
        jp.comp[c].tq = seg[6 + 3 * c + 2];
        jp.max_hs = std::max(jp.max_hs, hs);
        jp.max_vs = std::max(jp.max_vs, vs);
    }
    jp.mcu_w = (W + 8 * jp.max_hs - 1) / (8 * jp.max_hs);
    jp.mcu_h = (H + 8 * jp.max_vs - 1) / (8 * jp.max_vs);
    uint64_t total_blks = 0;
    for (int c = 0; c < nf; ++c) {
        jp.comp[c].bw = jp.mcu_w * jp.comp[c].hs;
        jp.comp[c].bh = jp.mcu_h * jp.comp[c].vs;
        total_blks += uint64_t(jp.comp[c].bw) * uint64_t(jp.comp[c].bh);
    }
    if (total_blks == 0 || total_blks > MAX_BLOCKS) return false;
    return true;
}

bool parse_and_decode_prog_jpg(const uint8_t* data, size_t len, ProgJpg& pj) {
    if (len < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t pos = 2;
    size_t pre_start = 0;
    bool seen_sof = false;
    bool seen_eoi = false;
    uint16_t cur_ri = 0;
    int cur_dc_id[4] = {-1, -1, -1, -1};
    int cur_ac_id[4] = {-1, -1, -1, -1};

    while (pos + 1 < len) {
        if (data[pos] != 0xFF) return false;
        while (pos < len && data[pos] == 0xFF) ++pos;
        if (pos >= len) return false;
        uint8_t m = data[pos++];
        if (m == 0xD9) {
            seen_eoi = true;
            pj.tail_start = pre_start;
            break;
        }
        if (m == 0x00 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) return false;

        if (pos + 2 > len) return false;
        uint16_t L = (uint16_t(data[pos]) << 8) | data[pos + 1];
        if (L < 2 || pos + L > len) return false;
        const uint8_t* seg = data + pos + 2;
        size_t slen = L - 2;

        if (m == 0xC2) {
            if (seen_sof) return false;
            if (!parse_sof_segment(seg, slen, m, pj.base)) return false;
            for (int c = 0; c < pj.base.nf; ++c) {
                pj.base.coefs[c].clear_to(size_t(pj.base.comp[c].bh) * size_t(pj.base.comp[c].bw));
            }
            seen_sof = true;
        } else if (m == 0xC0 || m == 0xC1 || (m >= 0xC3 && m <= 0xCF && m != 0xC4 && m != 0xCC)) {
            return false;
        } else if (m == 0xDD) {
            if (slen != 2) return false;
            cur_ri = (uint16_t(seg[0]) << 8) | seg[1];
        } else if (m == 0xC4) {
            size_t off = 0;
            while (off < slen) {
                if (off + 17 > slen) return false;
                uint8_t info = seg[off++];
                int tc = info >> 4;
                int th = info & 0xF;
                if (tc > 1 || th > 3) return false;
                uint8_t bits[17]{};
                int nvals = 0;
                for (int l = 1; l <= 16; ++l) {
                    bits[l] = seg[off++];
                    nvals += bits[l];
                }
                if (nvals > 256 || off + nvals > slen) return false;
                if (pj.huff_pool.size() >= 256) return false;
                HuffTable ht;
                if (!ht.build(bits, seg + off, nvals)) return false;
                int idx = int(pj.huff_pool.size());
                pj.huff_pool.push_back(ht);
                if (tc == 0) cur_dc_id[th] = idx;
                else cur_ac_id[th] = idx;
                off += nvals;
            }
        } else if (m == 0xDA) {
            if (!seen_sof || pj.scans.size() >= MAX_PROG_SCANS) return false;
            ProgScan sc;
            if (!validate_prog_scan_header(pj, seg, slen, cur_dc_id, cur_ac_id, cur_ri, sc)) return false;
            sc.pre_start = pre_start;
            sc.pre_end = pos + L;
            sc.ecs_start = pos + L;

            size_t cur = sc.ecs_start;
            while (cur + 1 < len) {
                const uint8_t* f = static_cast<const uint8_t*>(std::memchr(data + cur, 0xFF, len - cur));
                if (!f || size_t(f - data) + 1 >= len) { cur = len; break; }
                size_t fp = size_t(f - data);
                uint8_t nxt = data[fp + 1];
                if (nxt == 0x00 || (nxt >= 0xD0 && nxt <= 0xD7) || nxt == 0xFF) {
                    cur = fp + 2;
                    continue;
                }
                cur = fp;
                break;
            }
            if (cur >= len || data[cur] != 0xFF || cur + 1 >= len) return false;
            sc.ecs_end = cur;
            pj.scans.push_back(std::move(sc));
            pre_start = cur;
            pos = cur;
            continue;
        }
        pos += L;
    }

    if (!seen_sof || !seen_eoi || pj.scans.empty()) return false;

    // A scan needs the earlier ones that hold bits of the same coefficients. All others can be read at the same time.
    const int n = int(pj.scans.size());
    std::vector<int> step(size_t(n), 0);
    int steps = 1;
    for (int i = 0; i < n; ++i) {
        const ProgScan& a = pj.scans[size_t(i)];
        for (int j = 0; j < i; ++j) {
            const ProgScan& b = pj.scans[size_t(j)];
            bool shared = false;
            for (int x = 0; x < a.ns; ++x) for (int y = 0; y < b.ns; ++y) shared = shared || a.comp_idx[x] == b.comp_idx[y];
            if (shared && a.ss <= b.se && b.ss <= a.se) step[size_t(i)] = std::max(step[size_t(i)], step[size_t(j)] + 1);
        }
        steps = std::max(steps, step[size_t(i)] + 1);
    }
    std::atomic<bool> ok{true};
    for (int s = 0; s < steps && ok; ++s) {
        std::vector<int> now;
        for (int i = 0; i < n; ++i) if (step[size_t(i)] == s) now.push_back(i);
        parallel_for(int(now.size()), [&](int i) {
            ProgScan& sc = pj.scans[size_t(now[size_t(i)])];
            if (ok && !parse_and_decode_prog_scan(data + sc.ecs_start, sc.ecs_end - sc.ecs_start, pj, sc)) ok = false;
        });
    }
    return ok;
}

std::vector<uint8_t> reconstruct_prog_ecs(const ProgJpg& pj, const ProgScan& sc, bool pad_one, bool own_breaks) {
    const ParsedJpg& jp = pj.base;
    JpgBitWriter bw;
    bw.reserve((sc.ecs_end > sc.ecs_start ? sc.ecs_end - sc.ecs_start : 64) + 64);

    auto flush_pad = [&]() { bw.flush_pad(pad_one); };

    const bool is_dc = (sc.ss == 0);
    const bool is_first = (sc.ah == 0);
    const int al = sc.al;
    const int ah = sc.ah;
    const int ri = sc.restart_interval;

    int prev_dc[4] = {0, 0, 0, 0};
    int expected_rst = 0;
    int eobrun = 0;
    int mcu_cnt = 0;
    std::vector<uint8_t> eob_corr;
    eob_corr.reserve(PROG_MAX_CORR_BITS + 64);

    auto emit_eobrun = [&](const HuffTable& act) -> bool {
        if (eobrun == 0) return true;
        int nbits = 0;
        int t = eobrun;
        while ((t >>= 1) != 0) ++nbits;
        uint8_t rs = uint8_t(nbits << 4);
        if (!act.has_sym[rs]) return false;
        bw.put_bits(act.enc_code[rs], act.enc_len[rs]);
        if (nbits > 0) {
            bw.put_bits(uint32_t(eobrun), nbits);
        }
        for (uint8_t cb : eob_corr) bw.put_bits(cb, 1);
        eob_corr.clear();
        eobrun = 0;
        return true;
    };

    size_t next_break = 0;
    auto handle_rst = [&](const HuffTable* act_for_eob) -> bool {
        if (own_breaks && next_break < sc.breaks.size() && sc.breaks[next_break] == uint32_t(mcu_cnt)) {
            ++next_break;
            if (act_for_eob && !emit_eobrun(*act_for_eob)) return false;
        }
        if (ri && mcu_cnt > 0 && (mcu_cnt % ri) == 0) {
            if (act_for_eob && !emit_eobrun(*act_for_eob)) return false;
            flush_pad();
            bw.byte(0xFF);
            bw.byte(uint8_t(0xD0 + expected_rst));
            expected_rst = (expected_rst + 1) & 7;
            std::memset(prev_dc, 0, sizeof(prev_dc));
            eobrun = 0;
            eob_corr.clear();
        }
        return true;
    };

    if (is_dc && sc.ns > 1) {
        for (int my = 0; my < jp.mcu_h; ++my) {
            for (int mx = 0; mx < jp.mcu_w; ++mx) {
                if (!handle_rst(nullptr)) return {};
                for (int si = 0; si < sc.ns; ++si) {
                    int c = sc.comp_idx[si];
                    const auto& ci = jp.comp[c];
                    const HuffTable* dct = is_first ? &pj.huff_pool[sc.dc_tab_idx[si]] : nullptr;
                    for (int r = 0; r < ci.vs; ++r) {
                        int by = my * ci.vs + r;
                        for (int cc = 0; cc < ci.hs; ++cc) {
                            int bx = mx * ci.hs + cc;
                            const int16_t* blk = jp.coefs[c].data() + (size_t(by) * ci.bw + bx) * 64;
                            if (is_first) {
                                int dc = dc_arith_shift(blk[0], al);
                                int diff = dc - prev_dc[si];
                                prev_dc[si] = dc;
                                int s = jpeg_cat(diff);
                                if (s > 11 || !dct->has_sym[s]) return {};
                                bw.put_bits(dct->enc_code[s], dct->enc_len[s]);
                                if (s > 0) {
                                    uint32_t bits = (diff < 0) ? uint32_t(diff + (1 << s) - 1) : uint32_t(diff);
                                    bw.put_bits(bits, s);
                                }
                            } else {
                                bw.put_bits((uint16_t(blk[0]) >> al) & 1U, 1);
                            }
                        }
                    }
                }
                ++mcu_cnt;
            }
        }
        flush_pad();
        return bw.take();
    }

    if (sc.ns != 1) return {};
    int c = sc.comp_idx[0];
    int bw_comp = jp.comp[c].bw;
    int scan_bw = 0, scan_bh = 0;
    comp_scan_dims(jp, c, scan_bw, scan_bh);
    if (scan_bw <= 0 || scan_bh <= 0 || scan_bw > jp.comp[c].bw || scan_bh > jp.comp[c].bh) return {};

    if (is_dc) {
        const HuffTable* dct = is_first ? &pj.huff_pool[sc.dc_tab_idx[0]] : nullptr;
        for (int by = 0; by < scan_bh; ++by) {
            for (int bx = 0; bx < scan_bw; ++bx) {
                if (!handle_rst(nullptr)) return {};
                const int16_t* blk = jp.coefs[c].data() + (size_t(by) * bw_comp + bx) * 64;
                if (is_first) {
                    int dc = dc_arith_shift(blk[0], al);
                    int diff = dc - prev_dc[0];
                    prev_dc[0] = dc;
                    int s = jpeg_cat(diff);
                    if (s > 11 || !dct->has_sym[s]) return {};
                    bw.put_bits(dct->enc_code[s], dct->enc_len[s]);
                    if (s > 0) {
                        uint32_t bits = (diff < 0) ? uint32_t(diff + (1 << s) - 1) : uint32_t(diff);
                        bw.put_bits(bits, s);
                    }
                } else {
                    bw.put_bits((uint16_t(blk[0]) >> al) & 1U, 1);
                }
                ++mcu_cnt;
            }
        }
        flush_pad();
        return bw.take();
    }

    const HuffTable& act = pj.huff_pool[sc.ac_tab_idx[0]];
    const int ss = sc.ss;
    const int se = sc.se;

    if (is_first) {
        for (int by = 0; by < scan_bh; ++by) {
            for (int bx = 0; bx < scan_bw; ++bx) {
                if (!handle_rst(&act)) return {};
                const int16_t* blk = jp.coefs[c].data() + (size_t(by) * bw_comp + bx) * 64;
                int r = 0;
                for (int k = ss; k <= se; ++k) {
                    int temp = ac_mag_shift(blk[k], al);
                    if (temp == 0) {
                        ++r;
                    } else {
                        if (!emit_eobrun(act)) return {};
                        while (r > 15) {
                            if (!act.has_sym[0xF0]) return {};
                            bw.put_bits(act.enc_code[0xF0], act.enc_len[0xF0]);
                            r -= 16;
                        }
                        int s = jpeg_cat(temp);
                        if (s == 0 || s > 10) return {};
                        uint8_t rs = uint8_t((r << 4) | s);
                        if (!act.has_sym[rs]) return {};
                        bw.put_bits(act.enc_code[rs], act.enc_len[rs]);
                        uint32_t bits = (temp < 0) ? uint32_t(temp + (1 << s) - 1) : uint32_t(temp);
                        bw.put_bits(bits, s);
                        r = 0;
                    }
                }
                if (r > 0) {
                    ++eobrun;
                    if (eobrun == 0x7FFF) {
                        if (!emit_eobrun(act)) return {};
                    }
                }
                ++mcu_cnt;
            }
        }
        if (!emit_eobrun(act)) return {};
        flush_pad();
        return bw.take();
    }

    // AC refinement scan (ah > 0, al == ah - 1)
    uint8_t block_corr[64];
    int zero_pos_corr[64];
    for (int by = 0; by < scan_bh; ++by) {
        for (int bx = 0; bx < scan_bw; ++bx) {
            if (!handle_rst(&act)) return {};
            const int16_t* blk = jp.coefs[c].data() + (size_t(by) * bw_comp + bx) * 64;
            int r = 0;
            int corr_len = 0;
            int emit_start = 0;

            for (int k = ss; k <= se; ++k) {
                int v = blk[k];
                int prev_mag = ac_mag_shift(v, ah);
                if (prev_mag != 0) {
                    block_corr[corr_len++] = uint8_t((std::abs(v) >> al) & 1);
                } else {
                    int cur_mag = ac_mag_shift(v, al);
                    if (cur_mag != 0) {
                        if (!emit_eobrun(act)) return {};
                        while (r >= 16) {
                            if (!act.has_sym[0xF0]) return {};
                            int zend = zero_pos_corr[15];
                            bw.put_bits(act.enc_code[0xF0], act.enc_len[0xF0]);
                            for (int i = emit_start; i < zend; ++i) bw.put_bits(block_corr[i], 1);
                            emit_start = zend;
                            r -= 16;
                            for (int z = 0; z < r; ++z) zero_pos_corr[z] = zero_pos_corr[z + 16];
                        }
                        uint8_t rs = uint8_t((r << 4) | 1);
                        if (!act.has_sym[rs]) return {};
                        bw.put_bits(act.enc_code[rs], act.enc_len[rs]);
                        bw.put_bits(v >= 0 ? 1U : 0U, 1);
                        for (int i = emit_start; i < corr_len; ++i) bw.put_bits(block_corr[i], 1);
                        emit_start = corr_len;
                        r = 0;
                    } else {
                        zero_pos_corr[r++] = corr_len;
                    }
                }
            }

            if (r > 0 || emit_start < corr_len) {
                ++eobrun;
                for (int i = emit_start; i < corr_len; ++i) eob_corr.push_back(block_corr[i]);
                if (eobrun == 0x7FFF || (!own_breaks && int(eob_corr.size()) > PROG_BE_FLUSH_THRESH)) {
                    if (!emit_eobrun(act)) return {};
                }
            }
            ++mcu_cnt;
        }
    }
    if (!emit_eobrun(act)) return {};
    flush_pad();
    return bw.take();
}

} // namespace

// ============================================================================
// 6. Public API: encode & decode (100% Bit-Exact Guaranteed)
// ============================================================================
std::vector<uint8_t> encode(const uint8_t* jpg_data, size_t len, Stats* out_stats) {
    if (!jpg_data && len > 0) throw std::invalid_argument("Null JPEG input");
    if (len > MAX_JPG_BYTES) throw std::invalid_argument("JPEG exceeds 256MB limit");

    ParsedJpg jp;
    Bands parts;
    std::vector<uint8_t> re_ecs;
    bool ok = false;
    try { ok = parse_headers(jpg_data, len, jp) && code_while_reading(jpg_data, jp, parts, re_ecs); } catch (const std::runtime_error&) { ok = false; }
    std::vector<std::pair<uint32_t, uint8_t>> fixes;
    const size_t orig_ecs_len = jp.ecs_end - jp.ecs_start;
    ok = ok && re_ecs.size() == orig_ecs_len;
    if (ok && std::memcmp(re_ecs.data(), jpg_data + jp.ecs_start, orig_ecs_len) != 0) {
        // A few different bytes, for example 0-bits before a marker
        for (size_t i = 0; i < orig_ecs_len && ok; ++i) {
            if (re_ecs[i] != jpg_data[jp.ecs_start + i]) fixes.emplace_back(uint32_t(i), jpg_data[jp.ecs_start + i]);
            ok = fixes.size() <= 256;
        }
    }
    std::vector<uint8_t>().swap(re_ecs);

    std::vector<uint8_t> out;
    if (ok) {
        out.reserve(len);
        out.insert(out.end(), MAGIC, MAGIC + 4);
        out.push_back(1); // mode=1: DCT recompressed

        // Frame geometry + DHT/SOS metadata (reused verbatim from hdr!)
        compress_aux(jpg_data, uint32_t(jp.ecs_start), out);
        compress_aux(jpg_data + jp.ecs_end, uint32_t(len - jp.ecs_end), out);

        // Save pad fixes (usually 0 or 1 entry if 0-padded)
        put_u16(out, uint16_t(fixes.size()));
        for (const auto& fx : fixes) {
            put_u32(out, fx.first);
            out.push_back(fx.second);
        }

        put_bands(parts, out);

        // Only emit mode=1 if smaller than mode=0 fallback!
        if (out.size() < 9 + len) {
            if (out_stats) {
                out_stats->recompressed = true;
                out_stats->sof_marker = jp.sof_marker;
                out_stats->width = jp.W;
                out_stats->height = jp.H;
                out_stats->orig_bytes = len;
                out_stats->ecs_bytes = jp.ecs_end - jp.ecs_start;
                out_stats->out_bytes = out.size();
            }
            return out;
        }
    }

    // Mode 2: Progressive JPEG (SOF2) DCT recompression
    if (jp.sof_marker == 0xC2) {
        ProgJpg pj;
        if (parse_and_decode_prog_jpg(jpg_data, len, pj)) {
            bool prog_ok = true;
            uint64_t pad_ones_mask = 0;
            std::vector<std::vector<std::pair<uint32_t, uint8_t>>> scan_fixes(pj.scans.size());
            size_t total_fixes = 0;

            std::vector<uint8_t> pads(pj.scans.size(), 1);
            std::atomic<bool> all_match{true};
            // Checking the scans and coding the coefficients share the threads. Large scans first.
            std::vector<uint8_t> non_ecs;
            for (const auto& sc : pj.scans) non_ecs.insert(non_ecs.end(), jpg_data + sc.pre_start, jpg_data + sc.pre_end);
            non_ecs.insert(non_ecs.end(), jpg_data + pj.tail_start, jpg_data + len);
            pj.base.ecs_start = 0; // band_count() and the coder only need the size of the picture data
            pj.base.ecs_end = len - std::min(len, non_ecs.size());
            const int scans = int(pj.scans.size()), bands = band_count(pj.base);
            std::vector<int> order(static_cast<size_t>(scans));
            for (int i = 0; i < scans; ++i) order[size_t(i)] = i;
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return pj.scans[size_t(a)].ecs_end - pj.scans[size_t(a)].ecs_start > pj.scans[size_t(b)].ecs_end - pj.scans[size_t(b)].ecs_start; });
            BandPlanes planes(pj.base, non_ecs.data(), non_ecs.size());
            Bands coded(static_cast<size_t>(bands));
            std::vector<std::vector<codec_jpeg_ctx::Row>> models(static_cast<size_t>(worker_count(scans + bands)));
            std::atomic<bool> coded_ok{true};
            parallel_for_workers(scans + bands, [&](int i, int worker) {
                if (i >= scans) {
                    if (!all_match) return;
                    try { coded[size_t(i - scans)] = encode_band(pj.base, planes, i - scans, bands, models[size_t(worker)]); } catch (const std::runtime_error&) { coded_ok = false; }
                    return;
                }
                const size_t s = size_t(order[size_t(i)]);
                ProgScan& sc = pj.scans[s];
                const size_t orig_len = sc.ecs_end - sc.ecs_start;
                bool matched = false;
                // The usual rule for runs of empty blocks first, then the ends found in this file; each with 1 and 0 as filling bits.
                for (int attempt = 0; attempt < 4 && all_match; ++attempt) {
                    const bool pad_one = !(attempt & 1), own = attempt >= 2;
                    if (own && (matched || sc.breaks.size() > MAX_PROG_BREAKS)) break;
                    const auto re = reconstruct_prog_ecs(pj, sc, pad_one, own);
                    if (re.size() != orig_len) { attempt |= 1; continue; }
                    std::vector<std::pair<uint32_t, uint8_t>> fx;
                    for (size_t j = 0; j < orig_len && fx.size() <= MAX_PROG_FIXES_PER_SCAN; ++j) {
                        if (re[j] != jpg_data[sc.ecs_start + j]) fx.emplace_back(uint32_t(j), jpg_data[sc.ecs_start + j]);
                    }
                    if (fx.size() > MAX_PROG_FIXES_PER_SCAN || (matched && fx.size() >= scan_fixes[s].size())) continue;
                    matched = true;
                    sc.own_breaks = own;
                    pads[s] = pad_one;
                    scan_fixes[s] = std::move(fx);
                    if (scan_fixes[s].empty()) break;
                }
                if (!matched) all_match = false;
            });
            prog_ok = all_match;
            for (size_t s = 0; s < pj.scans.size(); ++s) {
                total_fixes += scan_fixes[s].size();
                pad_ones_mask |= uint64_t(pads[s]) << s;
            }
            prog_ok = prog_ok && total_fixes <= MAX_PROG_FIXES_TOTAL;

            if (prog_ok) {
                std::vector<uint8_t> p_out;
                p_out.reserve(len);
                p_out.insert(p_out.end(), MAGIC, MAGIC + 4);
                p_out.push_back(2); // mode=2: progressive DCT recompressed
                put_u16(p_out, uint16_t(pj.scans.size()));
                put_u32(p_out, uint32_t(pad_ones_mask & 0xFFFFFFFFULL));
                put_u32(p_out, uint32_t(pad_ones_mask >> 32));
                compress_aux(non_ecs.data(), uint32_t(non_ecs.size()), p_out);

                for (size_t s = 0; s < pj.scans.size(); ++s) {
                    const auto& sc = pj.scans[s];
                    put_u32(p_out, uint32_t(sc.pre_end - sc.pre_start));
                    put_u16(p_out, uint16_t(scan_fixes[s].size()));
                    for (const auto& fx : scan_fixes[s]) {
                        put_u32(p_out, fx.first);
                        p_out.push_back(fx.second);
                    }
                    put_u16(p_out, uint16_t(sc.own_breaks ? sc.breaks.size() : 0));
                    if (sc.own_breaks) for (const uint32_t b : sc.breaks) put_u32(p_out, b);
                }

                if (coded_ok) put_bands(coded, p_out);
                if (coded_ok && p_out.size() < 9 + len) {
                    if (out_stats) {
                        out_stats->recompressed = true;
                        out_stats->sof_marker = pj.base.sof_marker;
                        out_stats->width = pj.base.W;
                        out_stats->height = pj.base.H;
                        out_stats->orig_bytes = len;
                        out_stats->ecs_bytes = pj.base.ecs_end;
                        out_stats->out_bytes = p_out.size();
                    }
                    return p_out;
                }
            }
        }
    }

    // Mode 0: the file as it is, or packed like a header if that helps
    std::vector<uint8_t> raw_out;
    raw_out.reserve(9 + len);
    raw_out.insert(raw_out.end(), MAGIC, MAGIC + 4);
    raw_out.push_back(0);
    compress_aux(jpg_data, uint32_t(len), raw_out);
    if (out_stats) {
        out_stats->recompressed = false;
        out_stats->sof_marker = jp.sof_marker;
        out_stats->width = jp.W;
        out_stats->height = jp.H;
        out_stats->orig_bytes = len;
        out_stats->ecs_bytes = (jp.ecs_end > jp.ecs_start) ? (jp.ecs_end - jp.ecs_start) : 0;
        out_stats->out_bytes = raw_out.size();
    }
    return raw_out;
}

std::vector<uint8_t> decode(const uint8_t* blob, size_t len) {
    if (!blob || len < 9) throw std::runtime_error("LLJ4 blob too short");
    if (std::memcmp(blob, MAGIC, 4) != 0) throw std::runtime_error("Not an LLJ4 stream");
    const uint8_t* p = blob + 4;
    const uint8_t* end = blob + len;
    uint8_t mode = *p++;

    if (mode == 0) {
        std::vector<uint8_t> raw;
        decompress_aux(p, end, raw);
        return raw;
    }
    if (mode == 2) {
        if (end - p < 10) throw std::runtime_error("LLJ4 truncated mode=2 header");
        uint16_t num_scans = get_u16(p); p += 2;
        uint64_t pad_ones_mask = uint64_t(get_u32(p)); p += 4;
        pad_ones_mask |= (uint64_t(get_u32(p)) << 32); p += 4;
        if (num_scans == 0 || num_scans > MAX_PROG_SCANS) {
            throw std::runtime_error("LLJ4 invalid progressive scan count");
        }

        std::vector<uint8_t> non_ecs;
        decompress_aux(p, end, non_ecs);

        std::vector<uint32_t> pre_lens(num_scans);
        std::vector<std::vector<std::pair<uint32_t, uint8_t>>> scan_fixes(num_scans);
        std::vector<std::vector<uint32_t>> scan_breaks(num_scans);
        size_t total_pre = 0;
        size_t total_fixes = 0;
        for (uint16_t s = 0; s < num_scans; ++s) {
            if (end - p < 6) throw std::runtime_error("LLJ4 truncated progressive scan meta");
            uint32_t plen = get_u32(p); p += 4;
            uint16_t nfix = get_u16(p); p += 2;
            if (nfix > MAX_PROG_FIXES_PER_SCAN || total_fixes + nfix > MAX_PROG_FIXES_TOTAL) {
                throw std::runtime_error("LLJ4 progressive fixup count out of bounds");
            }
            if (size_t(end - p) < size_t(nfix) * 5) {
                throw std::runtime_error("LLJ4 truncated progressive fixup entries");
            }
            if (plen > non_ecs.size() - total_pre) {
                throw std::runtime_error("LLJ4 progressive prefix length out of bounds");
            }
            pre_lens[s] = plen;
            total_pre += plen;
            scan_fixes[s].reserve(nfix);
            for (uint16_t i = 0; i < nfix; ++i) {
                uint32_t off = get_u32(p); p += 4;
                uint8_t val = *p++;
                scan_fixes[s].emplace_back(off, val);
            }
            total_fixes += nfix;
            if (end - p < 2) throw std::runtime_error("LLJ4 truncated progressive scan meta");
            const uint16_t nbreaks = get_u16(p); p += 2;
            if (size_t(end - p) < size_t(nbreaks) * 4) throw std::runtime_error("LLJ4 truncated progressive runs");
            for (uint16_t i = 0; i < nbreaks; ++i, p += 4) scan_breaks[s].push_back(get_u32(p));
        }

        // Re-parse markers across each scan prefix in non_ecs
        ProgJpg pj;
        pj.scans.reserve(num_scans);
        bool seen_sof = false;
        uint16_t cur_ri = 0;
        int cur_dc_id[4] = {-1, -1, -1, -1};
        int cur_ac_id[4] = {-1, -1, -1, -1};
        size_t pre_off = 0;

        for (uint16_t s = 0; s < num_scans; ++s) {
            size_t p_start = pre_off;
            size_t p_end = pre_off + pre_lens[s];
            pre_off = p_end;

            size_t pos = p_start;
            if (s == 0) {
                if (p_end - p_start < 4 || non_ecs[pos] != 0xFF || non_ecs[pos + 1] != 0xD8) {
                    throw std::runtime_error("LLJ4 corrupt progressive SOI");
                }
                pos += 2;
            }
            bool seen_sos = false;
            while (pos + 1 < p_end) {
                if (non_ecs[pos] != 0xFF) throw std::runtime_error("LLJ4 corrupt progressive marker sync");
                while (pos < p_end && non_ecs[pos] == 0xFF) ++pos;
                if (pos >= p_end) throw std::runtime_error("LLJ4 truncated progressive marker");
                uint8_t m = non_ecs[pos++];
                if (m == 0x00 || m == 0xD8 || m == 0xD9 || (m >= 0xD0 && m <= 0xD7)) {
                    throw std::runtime_error("LLJ4 unexpected marker in progressive prefix");
                }
                if (pos + 2 > p_end) throw std::runtime_error("LLJ4 truncated progressive segment length");
                uint16_t L = (uint16_t(non_ecs[pos]) << 8) | non_ecs[pos + 1];
                if (L < 2 || pos + L > p_end) throw std::runtime_error("LLJ4 invalid progressive segment length");
                const uint8_t* seg = non_ecs.data() + pos + 2;
                size_t slen = L - 2;

                if (m == 0xC2) {
                    if (seen_sof || !parse_sof_segment(seg, slen, m, pj.base)) {
                        throw std::runtime_error("LLJ4 invalid SOF2 header");
                    }
                    seen_sof = true;
                } else if (m == 0xDD) {
                    if (slen != 2) throw std::runtime_error("LLJ4 corrupt progressive DRI");
                    cur_ri = (uint16_t(seg[0]) << 8) | seg[1];
                } else if (m == 0xC4) {
                    size_t off = 0;
                    while (off < slen) {
                        if (off + 17 > slen) throw std::runtime_error("LLJ4 corrupt progressive DHT");
                        uint8_t info = seg[off++];
                        int tc = info >> 4, th = info & 0xF;
                        if (tc > 1 || th > 3) throw std::runtime_error("LLJ4 invalid progressive DHT index");
                        uint8_t bits[17]{};
                        int nvals = 0;
                        for (int l = 1; l <= 16; ++l) { bits[l] = seg[off++]; nvals += bits[l]; }
                        if (nvals > 256 || off + nvals > slen) throw std::runtime_error("LLJ4 corrupt progressive DHT body");
                        if (pj.huff_pool.size() >= 256) throw std::runtime_error("LLJ4 too many progressive DHT tables");
                        HuffTable ht;
                        if (!ht.build(bits, seg + off, nvals)) throw std::runtime_error("LLJ4 invalid progressive Huffman table");
                        int idx = int(pj.huff_pool.size());
                        pj.huff_pool.push_back(ht);
                        if (tc == 0) cur_dc_id[th] = idx;
                        else cur_ac_id[th] = idx;
                        off += nvals;
                    }
                } else if (m == 0xDA) {
                    if (!seen_sof || pos + L != p_end) throw std::runtime_error("LLJ4 invalid progressive SOS boundary");
                    ProgScan sc;
                    if (!validate_prog_scan_header(pj, seg, slen, cur_dc_id, cur_ac_id, cur_ri, sc)) {
                        throw std::runtime_error("LLJ4 invalid progressive SOS header");
                    }
                    sc.pre_start = p_start;
                    sc.pre_end = p_end;
                    sc.breaks = std::move(scan_breaks[s]);
                    sc.own_breaks = !sc.breaks.empty();
                    pj.scans.push_back(std::move(sc));
                    seen_sos = true;
                    break;
                }
                pos += L;
            }
            if (!seen_sos) throw std::runtime_error("LLJ4 missing progressive SOS in prefix");
        }
        if (!seen_sof || pj.scans.size() != num_scans) {
            throw std::runtime_error("LLJ4 incomplete progressive header");
        }

        decode_dct_stream(p, end, non_ecs.data(), non_ecs.size(), pj.base, nullptr);
        std::vector<std::vector<uint8_t>> scan_data(num_scans);
        parallel_for(num_scans, [&](int s) { scan_data[size_t(s)] = reconstruct_prog_ecs(pj, pj.scans[size_t(s)], ((pad_ones_mask >> s) & 1ULL) != 0, pj.scans[size_t(s)].own_breaks); });

        size_t tail_len = non_ecs.size() - total_pre;
        std::vector<uint8_t> jpg;
        if (non_ecs.size() > MAX_JPG_BYTES) throw std::runtime_error("LLJ4 output exceeds 256MB limit");
        jpg.reserve(non_ecs.size() + tail_len + 64);

        for (uint16_t s = 0; s < num_scans; ++s) {
            const auto& sc = pj.scans[s];
            jpg.insert(jpg.end(), non_ecs.begin() + ptrdiff_t(sc.pre_start), non_ecs.begin() + ptrdiff_t(sc.pre_end));
            auto& ecs = scan_data[s];
            if (ecs.empty()) throw std::runtime_error("LLJ4 failed progressive ECS reconstruction");
            for (const auto& fx : scan_fixes[s]) {
                if (fx.first >= ecs.size()) throw std::runtime_error("LLJ4 progressive fixup out of bounds");
                ecs[fx.first] = fx.second;
            }
            if (jpg.size() > MAX_JPG_BYTES - ecs.size()) {
                throw std::runtime_error("LLJ4 output exceeds 256MB limit");
            }
            jpg.insert(jpg.end(), ecs.begin(), ecs.end());
        }
        if (jpg.size() > MAX_JPG_BYTES - tail_len) {
            throw std::runtime_error("LLJ4 output exceeds 256MB limit");
        }
        jpg.insert(jpg.end(), non_ecs.begin() + ptrdiff_t(total_pre), non_ecs.end());
        return jpg;
    }
    if (mode != 1) throw std::runtime_error("Unsupported LLJ4 mode");

    std::vector<uint8_t> hdr, tail;
    decompress_aux(p, end, hdr);
    decompress_aux(p, end, tail);

    if (end - p < 2) throw std::runtime_error("LLJ4 truncated fixups");
    uint16_t nfix = get_u16(p); p += 2;
    if (size_t(end - p) < size_t(nfix) * 5) throw std::runtime_error("LLJ4 truncated fixup entries");
    std::vector<std::pair<uint32_t, uint8_t>> fixes;
    fixes.reserve(nfix);
    for (uint16_t i = 0; i < nfix; ++i) {
        uint32_t off = get_u32(p); p += 4;
        uint8_t val = *p++;
        fixes.emplace_back(off, val);
    }

    // Re-parse header markers (SOF0/1, DHT, DRI, SOS) cleanly using hdr
    ParsedJpg jp;
    // Construct pseudo [hdr + dummy] to parse header metadata cleanly up to ecs_start
    if (hdr.size() < 4 || hdr[0] != 0xFF || hdr[1] != 0xD8) throw std::runtime_error("LLJ4 corrupt JPEG header");
    size_t pos = 2;
    bool seen_sof = false, seen_sos = false;
    while (pos + 1 < hdr.size()) {
        if (hdr[pos] != 0xFF) { ++pos; continue; }
        while (pos < hdr.size() && hdr[pos] == 0xFF) ++pos;
        if (pos >= hdr.size()) break;
        uint8_t m = hdr[pos++];
        if (m == 0x00 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (pos + 2 > hdr.size()) break;
        uint16_t L = (uint16_t(hdr[pos]) << 8) | hdr[pos + 1];
        if (L < 2 || pos + L > hdr.size()) throw std::runtime_error("LLJ4 corrupt header marker");
        const uint8_t* seg = hdr.data() + pos + 2;
        size_t slen = L - 2;
        if (m == 0xC0 || m == 0xC1) {
            if (seen_sof || slen < 6) throw std::runtime_error("LLJ4 corrupt SOF header");
            int prec = seg[0];
            int H = (int(seg[1]) << 8) | seg[2];
            int W = (int(seg[3]) << 8) | seg[4];
            int nf = seg[5];
            if (prec != 8 || H <= 0 || W <= 0 || (nf != 1 && nf != 3)) {
                throw std::runtime_error("LLJ4 invalid SOF parameters");
            }
            if (slen != size_t(6 + 3 * nf)) throw std::runtime_error("LLJ4 invalid SOF length");
            jp.sof_marker = m; jp.H = H; jp.W = W; jp.nf = nf;
            jp.max_hs = 1; jp.max_vs = 1;
            for (int c = 0; c < nf; ++c) {
                uint8_t hv = seg[6 + 3 * c + 1];
                int hs = hv >> 4, vs = hv & 0xF;
                if (hs < 1 || hs > 4 || vs < 1 || vs > 4) {
                    throw std::runtime_error("LLJ4 invalid SOF sampling factor");
                }
                jp.comp[c].id = seg[6 + 3 * c];
                jp.comp[c].hs = uint8_t(hs); jp.comp[c].vs = uint8_t(vs);
                jp.comp[c].tq = seg[6 + 3 * c + 2];
                jp.max_hs = std::max(jp.max_hs, hs); jp.max_vs = std::max(jp.max_vs, vs);
            }
            jp.mcu_w = (W + 8 * jp.max_hs - 1) / (8 * jp.max_hs);
            jp.mcu_h = (H + 8 * jp.max_vs - 1) / (8 * jp.max_vs);
            uint64_t total_blks = 0;
            for (int c = 0; c < nf; ++c) {
                jp.comp[c].bw = jp.mcu_w * jp.comp[c].hs;
                jp.comp[c].bh = jp.mcu_h * jp.comp[c].vs;
                total_blks += uint64_t(jp.comp[c].bw) * uint64_t(jp.comp[c].bh);
            }
            if (total_blks == 0 || total_blks > MAX_BLOCKS) {
                throw std::runtime_error("LLJ4 SOF block count out of bounds");
            }
            seen_sof = true;
        } else if (m == 0xDD) {
            if (slen != 2) throw std::runtime_error("LLJ4 corrupt DRI header");
            jp.restart_interval = (uint16_t(seg[0]) << 8) | seg[1];
        } else if (m == 0xC4) {
            size_t off = 0;
            while (off < slen) {
                if (off + 17 > slen) throw std::runtime_error("LLJ4 corrupt DHT header");
                uint8_t info = seg[off++];
                int tc = info >> 4, th = info & 0xF;
                if (tc > 1 || th > 3) throw std::runtime_error("LLJ4 invalid DHT index");
                uint8_t bits[17]{};
                int nvals = 0;
                for (int l = 1; l <= 16; ++l) { bits[l] = seg[off++]; nvals += bits[l]; }
                if (nvals > 256 || off + nvals > slen) throw std::runtime_error("LLJ4 corrupt DHT body");
                if (tc == 0) {
                    if (!jp.dc_tab[th].build(bits, seg + off, nvals)) throw std::runtime_error("LLJ4 invalid DC Huffman table");
                } else {
                    if (!jp.ac_tab[th].build(bits, seg + off, nvals)) throw std::runtime_error("LLJ4 invalid AC Huffman table");
                }
                off += nvals;
            }
        } else if (m == 0xDA) {
            if (!seen_sof || slen < 4) throw std::runtime_error("LLJ4 corrupt SOS header");
            int ns = seg[0];
            if (ns != jp.nf || slen != size_t(4 + 2 * ns)) throw std::runtime_error("LLJ4 invalid SOS length");
            for (int c = 0; c < ns; ++c) {
                uint8_t tdta = seg[1 + 2 * c + 1];
                int td = tdta >> 4, ta = tdta & 0xF;
                if (td > 3 || ta > 3 || !jp.dc_tab[td].valid || !jp.ac_tab[ta].valid) {
                    throw std::runtime_error("LLJ4 invalid SOS Huffman table index");
                }
                jp.comp[c].td = uint8_t(td);
                jp.comp[c].ta = uint8_t(ta);
            }
            seen_sos = true;
            break;
        }
        pos += L;
    }
    if (!seen_sof || !seen_sos) throw std::runtime_error("LLJ4 missing SOF/SOS in header");

    jp.ecs_end = len * 5 / 4; // a guess, only used to reserve memory
    std::unique_ptr<Rebuild> rebuild;
    decode_dct_stream(p, end, hdr.data(), hdr.size(), jp, &rebuild);
    auto ecs = rebuild->finish();
    if (ecs.empty()) throw std::runtime_error("LLJ4 failed ECS Huffman reconstruction");
    for (const auto& fx : fixes) {
        if (fx.first >= ecs.size()) throw std::runtime_error("LLJ4 fixup out of bounds");
        ecs[fx.first] = fx.second;
    }

    std::vector<uint8_t> jpg;
    jpg.reserve(hdr.size() + ecs.size() + tail.size());
    jpg.insert(jpg.end(), hdr.begin(), hdr.end());
    jpg.insert(jpg.end(), ecs.begin(), ecs.end());
    jpg.insert(jpg.end(), tail.begin(), tail.end());
    return jpg;
}

} // namespace codec_jpeg_ll
