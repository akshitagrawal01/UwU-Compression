#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_jpeg_ll {

constexpr uint32_t MAX_JPG_BYTES = 268435456U; // 256 MB safety cap

struct Stats {
    bool recompressed = false;
    uint8_t sof_marker = 0;
    int width = 0;
    int height = 0;
    size_t orig_bytes = 0;
    size_t ecs_bytes = 0;
    size_t out_bytes = 0;
};

// Compresses a JPEG file bit-exactly into the LLJ4 container format.
// Baseline / Extended sequential (SOF0 / SOF1) scans use mode=1 DCT coefficient coding;
// Progressive (SOF2) scans use mode=2 DCT coefficient coding;
// unsupported / exotic JPEGs cleanly fall back to mode=0 lossless framing so
// decode(encode(jpg)) is ALWAYS byte-for-byte identical to the input file.
std::vector<uint8_t> encode(const uint8_t* jpg_data, size_t len, Stats* out_stats = nullptr);

// Reconstructs the exact original JPEG file bytes from an LLJ4 stream.
std::vector<uint8_t> decode(const uint8_t* blob, size_t len);

} // namespace codec_jpeg_ll
