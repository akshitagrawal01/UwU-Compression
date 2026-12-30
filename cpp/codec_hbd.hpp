#pragma once
// UHB1: lossless coding of images with 8 to 16 bits per sample and 1 to 4 channels
// (gray, gray+alpha, RGB, RGBA). See docs/BITSTREAM_SPEC.md section 5.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_hbd {

constexpr int MAX_DIM = 65535;
constexpr uint64_t MAX_PIXELS = 134217728ULL; // same limit as codec_ll

struct EncodeOptions {
    bool fast = false; // skip the least-squares predictor: about 3x faster both ways, larger files
    int stripes = 0;   // 0 = automatic (depends only on the image size)
    int threads = 0;   // 0 = automatic; never changes the output
};

struct Info {
    int H = 0, W = 0, channels = 0, depth = 0, stripes = 0;
    bool fast = false;
};

// Reads the header only. Throws std::runtime_error when it is not a valid UHB1 header.
Info read_info(const uint8_t* blob, size_t len);

// px: H*W*channels samples, interleaved, each in 0 .. 2^depth - 1.
std::vector<uint8_t> encode(const uint16_t* px, int H, int W, int channels, int depth,
                            const EncodeOptions& opt = {});

std::vector<uint16_t> decode(const uint8_t* blob, size_t len, Info& info, int threads = 0);

} // namespace codec_hbd
