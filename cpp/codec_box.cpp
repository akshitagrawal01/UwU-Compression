#include "codec_box.hpp"

#include "codec_crc.hpp"

#include <cstring>
#include <map>

namespace codec_box {
namespace {

constexpr char MAGIC[5] = "UWU1";
constexpr const char* REQUIRED[] = {"IMG ", "ALPH", "TILE", "ANIM", "FRAM", "JPEG"};

bool known_required(const char* name) {
    for (const char* k : REQUIRED) if (std::memcmp(name, k, 4) == 0) return true;
    return false;
}

inline bool is_capital(char c) { return c >= 'A' && c <= 'Z'; }

void check_name(const uint8_t* p) {
    for (int i = 0; i < 4; ++i) if (p[i] < 32 || p[i] > 126) throw std::runtime_error("Damaged .uwu file: bad chunk name");
}

// p: the name and size of the chunk
uint32_t checksum(const uint8_t* blob, const uint8_t* p, const uint8_t* data, size_t size) {
    return codec_crc::crc32(data, size, codec_crc::crc32(p, 8, codec_crc::crc32(blob, HEADER_BYTES)));
}

} // namespace

bool is_uwu(const uint8_t* blob, size_t len) {
    return blob && len >= 4 && std::memcmp(blob, MAGIC, 4) == 0;
}

Header read_header(const uint8_t* b, size_t len) {
    if (!is_uwu(b, len)) throw std::runtime_error("Not a .uwu file of this version (it must start with \"UWU1\")");
    if (len < HEADER_BYTES) throw NeedMore("The .uwu file header is incomplete");
    Header h;
    if (b[4] > uint8_t(FileKind::Jpeg)) throw std::runtime_error("This .uwu file was made by a newer version");
    h.kind = FileKind(b[4]);
    h.channels = b[5];
    h.depth = b[6];
    h.orientation = b[7];
    h.W = get_u32(b + 8);
    h.H = get_u32(b + 12);
    if (h.channels < 1 || h.channels > 4 || h.depth < 8 || h.depth > 16 || h.orientation < 1 || h.orientation > 8)
        throw std::runtime_error("Damaged .uwu file: bad header");
    if (h.W == 0 || h.H == 0 || h.W > 65535 || h.H > 65535) throw std::runtime_error("Damaged .uwu file: bad image size");
    return h;
}

const Chunk* File::find(const char* name) const {
    for (const auto& c : chunks) if (std::memcmp(c.name, name, 4) == 0) return &c;
    return nullptr;
}

const Chunk& File::need(const char* name) const {
    const Chunk* c = find(name);
    if (!c) throw std::runtime_error(std::string("Damaged .uwu file: chunk \"") + name + "\" is missing");
    return *c;
}

void verify_chunk(const uint8_t* blob, const Chunk& c) {
    if (checksum(blob, c.v.data - CHUNK_HEADER_BYTES, c.v.data, c.v.size) != c.crc)
        throw std::runtime_error(std::string("Damaged .uwu file: the checksum of chunk \"") + c.name + "\" does not match");
}

File parse(const uint8_t* b, size_t len, bool verify) {
    File f;
    f.head = read_header(b, len);
    for (size_t pos = HEADER_BYTES; pos < len;) {
        if (len - pos < CHUNK_HEADER_BYTES) throw std::runtime_error("The .uwu file is truncated");
        Chunk c;
        check_name(b + pos);
        std::memcpy(c.name, b + pos, 4);
        c.v.size = get_u32(b + pos + 4);
        c.crc = get_u32(b + pos + 8);
        pos += CHUNK_HEADER_BYTES;
        if (c.v.size > len - pos) throw std::runtime_error("The .uwu file is truncated");
        c.v.data = b + pos;
        pos += c.v.size;
        if (is_capital(c.name[0]) && !known_required(c.name))
            throw std::runtime_error(std::string("This .uwu file was made by a newer version (chunk \"") + c.name + "\")");
        const bool frame = std::memcmp(c.name, "FRAM", 4) == 0;
        // frames are the only long list, so this check stays cheap
        if (!frame) {
            size_t others = 0;
            for (const auto& o : f.chunks) {
                if (std::memcmp(o.name, "FRAM", 4) == 0) continue;
                if (std::memcmp(o.name, c.name, 4) == 0) throw std::runtime_error("Damaged .uwu file: repeated chunk");
                if (++others > 64) throw std::runtime_error("Damaged .uwu file: too many chunks");
            }
        }
        if (f.chunks.size() >= MAX_CHUNKS) throw std::runtime_error("Damaged .uwu file: too many chunks");
        if (verify) verify_chunk(b, c);
        f.chunks.push_back(c);
    }
    return f;
}

View find_preview(const uint8_t* b, size_t len, Header& head) {
    head = read_header(b, len);
    for (size_t pos = HEADER_BYTES, i = 0; i < 64; ++i) {
        if (len - pos < CHUNK_HEADER_BYTES) throw NeedMore("The preview is not complete yet");
        check_name(b + pos);
        const size_t size = get_u32(b + pos + 4);
        const uint32_t crc = get_u32(b + pos + 8);
        const bool prev = std::memcmp(b + pos, "prev", 4) == 0;
        if (is_capital(char(b[pos]))) return {}; // image data: the preview must come before it
        pos += CHUNK_HEADER_BYTES;
        if (size > len - pos) throw NeedMore("The preview is not complete yet");
        if (prev) {
            const Chunk c{"prev", {b + pos, size}, crc};
            verify_chunk(b, c);
            return c.v;
        }
        pos += size;
    }
    return {};
}

std::vector<uint8_t> start_file(const Header& h) {
    std::vector<uint8_t> f(MAGIC, MAGIC + 4);
    f.push_back(uint8_t(h.kind));
    f.push_back(uint8_t(h.channels));
    f.push_back(uint8_t(h.depth));
    f.push_back(uint8_t(h.orientation));
    put_u32(f, h.W);
    put_u32(f, h.H);
    return f;
}

void add_chunk(std::vector<uint8_t>& f, const char* name, const uint8_t* data, size_t size) {
    if (size > 0xFFFFFFFFu) throw std::invalid_argument("A .uwu chunk is limited to 4 GB");
    if (f.size() < HEADER_BYTES) throw std::logic_error("add_chunk needs a file with a header");
    const size_t at = f.size();
    f.insert(f.end(), name, name + 4);
    put_u32(f, uint32_t(size));
    put_u32(f, checksum(f.data(), f.data() + at, data, size));
    if (size) f.insert(f.end(), data, data + size);
}

void add_chunk(std::vector<uint8_t>& f, const char* name, const std::vector<uint8_t>& data) {
    add_chunk(f, name, data.data(), data.size());
}

JpegInfo read_jpeg(const uint8_t* jpg, size_t len) {
    JpegInfo out;
    if (!jpg || len < 4 || jpg[0] != 0xFF || jpg[1] != 0xD8) return out;
    std::map<uint8_t, std::vector<uint8_t>> icc_parts;
    uint8_t icc_total = 0;

    size_t pos = 2;
    while (pos + 1 < len) {
        if (jpg[pos] != 0xFF) { ++pos; continue; }
        while (pos < len && jpg[pos] == 0xFF) ++pos;
        if (pos >= len) break;
        const uint8_t m = jpg[pos++];
        if (m == 0x00 || m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) continue;
        if (m == 0xD9 || m == 0xDA) break; // stop at SOS / EOI
        if (pos + 2 > len) break;
        const size_t L = (size_t(jpg[pos]) << 8) | jpg[pos + 1];
        if (L < 2 || pos + L > len) break;

        const uint8_t* seg = jpg + pos + 2;
        const size_t slen = L - 2;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC && slen >= 6) { // SOFn
            out.H = (int(seg[1]) << 8) | seg[2];
            out.W = (int(seg[3]) << 8) | seg[4];
            out.components = seg[5];
        } else if (m == 0xE1) {
            static const char exif_hdr[] = "Exif\0";                       // 6 bytes with the final 0
            static const char xmp_hdr[] = "http://ns.adobe.com/xap/1.0/"; // 29 bytes with the final 0
            if (out.exif.empty() && slen > 6 && std::memcmp(seg, exif_hdr, 6) == 0) {
                out.exif.assign(seg + 6, seg + slen);
            } else if (out.xmp.empty() && slen > 29 && std::memcmp(seg, xmp_hdr, 29) == 0) {
                out.xmp.assign(seg + 29, seg + slen);
            }
        } else if (m == 0xE2) {
            if (slen > 14 && std::memcmp(seg, "ICC_PROFILE", 12) == 0) {
                const uint8_t seq = seg[12], cnt = seg[13];
                if (seq >= 1 && seq <= cnt) {
                    icc_total = cnt;
                    icc_parts[seq].assign(seg + 14, seg + slen);
                }
            }
        }
        pos += L;
    }
    if (icc_total > 0 && icc_parts.size() == icc_total) {
        for (const auto& [seq, part] : icc_parts) out.icc.insert(out.icc.end(), part.begin(), part.end());
    }
    return out;
}

int exif_orientation(const uint8_t* e, size_t n) {
    if (!e || n < 14) return 1;
    const bool le = e[0] == 'I' && e[1] == 'I';
    if (!le && !(e[0] == 'M' && e[1] == 'M')) return 1;
    auto u16 = [&](size_t o) { return le ? e[o] | (e[o + 1] << 8) : (e[o] << 8) | e[o + 1]; };
    auto u32 = [&](size_t o) { return le ? size_t(u16(o)) | (size_t(u16(o + 2)) << 16) : (size_t(u16(o)) << 16) | size_t(u16(o + 2)); };
    const size_t ifd = u32(4);
    if (ifd > n - 2) return 1;
    const int count = u16(ifd);
    for (int i = 0; i < count; ++i) {
        const size_t p = ifd + 2 + size_t(i) * 12;
        if (p + 12 > n) break;
        if (u16(p) == 0x0112) {
            const int v = u16(p + 8);
            return v >= 1 && v <= 8 ? v : 1;
        }
    }
    return 1;
}

} // namespace codec_box
