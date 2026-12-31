#pragma once
// The .uwu container: a 16-byte header, then chunks {name[4], u32 size, u32 checksum, data} until the end of the file.
// See docs/BITSTREAM_SPEC.md section 4.
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace codec_box {

constexpr size_t HEADER_BYTES = 16;
constexpr size_t CHUNK_HEADER_BYTES = 12;
constexpr size_t MAX_CHUNKS = 70000; // 65535 animation frames plus metadata

enum class FileKind : uint8_t { Image = 0, Tiled = 1, Animation = 2, Jpeg = 3 };

struct Header {
    FileKind kind = FileKind::Image;
    int channels = 3;    // 1 gray, 2 gray+alpha, 3 RGB, 4 RGBA
    int depth = 8;       // 8..16
    int orientation = 1; // EXIF 1..8
    uint32_t W = 0, H = 0;
};

struct View {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct Chunk {
    char name[5] = {};
    View v;
    uint32_t crc = 0;
};

// Thrown when a valid file stops before the wanted part.
struct NeedMore : std::runtime_error {
    using std::runtime_error::runtime_error;
};

inline void put_u32(std::vector<uint8_t>& o, uint32_t v) {
    for (int i = 0; i < 4; ++i) o.push_back(uint8_t(v >> (8 * i)));
}
inline uint32_t get_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

bool is_uwu(const uint8_t* blob, size_t len);

// Checks and reads the 16-byte header.
Header read_header(const uint8_t* blob, size_t len);

struct File {
    Header head;
    std::vector<Chunk> chunks; // point into the caller's buffer
    const Chunk* find(const char* name) const;
    const Chunk& need(const char* name) const; // throws when missing
};

// Reads the whole file. Throws on anything that does not add up, on unknown chunks whose name starts
// with a capital letter (a decoder must understand those), and on repeated chunks other than "FRAM".
// With `verify` it also reads all data and throws when a checksum does not match.
File parse(const uint8_t* blob, size_t len, bool verify = true);

// Throws when the checksum of a chunk does not match. It covers the file header, the chunk's name and size, and its data.
void verify_chunk(const uint8_t* blob, const Chunk& c);

// Finds the preview in the first bytes of a file. Returns {nullptr, 0} when the file has none and
// throws NeedMore when blob ends too early to tell.
View find_preview(const uint8_t* blob, size_t len, Header& head);

std::vector<uint8_t> start_file(const Header& h);
// `file` must begin with the header from start_file().
void add_chunk(std::vector<uint8_t>& file, const char* name, const uint8_t* data, size_t size);
void add_chunk(std::vector<uint8_t>& file, const char* name, const std::vector<uint8_t>& data);

struct JpegInfo {
    int W = 0, H = 0, components = 0;
    std::vector<uint8_t> exif, xmp, icc; // empty when missing
};
// Reads size and metadata from a JPEG file. W stays 0 when there is no frame header.
JpegInfo read_jpeg(const uint8_t* jpg, size_t len);

// Orientation tag (1..8) of an EXIF block that starts with "II" or "MM"; 1 when missing or damaged.
int exif_orientation(const uint8_t* exif, size_t len);

} // namespace codec_box
