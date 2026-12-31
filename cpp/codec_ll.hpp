#pragma once
// Lossless codec for 8-bit RGB images.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_ll {

constexpr uint32_t MAX_DIM = 65535;
constexpr uint64_t MAX_PIXELS = 134217728ULL; // 128 MP DoS guard

struct EncodeOptions {
    int stripes = -1;  // independently coded rows of the photo model: -1 = from the image size, else 1..64
    int match = -1;    // search for repeated areas: -1 = automatic, 0 = never, 1 = always
    int threads = 0;   // most threads to use, 0 = one per CPU; does not change the output
    bool fast = false; // quicker to encode and decode, slightly larger files
};

// The output depends only on the image and the options, not on the CPU or the number of threads.
// Throws std::invalid_argument for invalid input or damaged data.
std::vector<uint8_t> encode(const uint8_t* rgb, int H, int W, const EncodeOptions& opt = {});

// Returns tightly packed RGB (H*W*3).
std::vector<uint8_t> decode(const uint8_t* blob, size_t len, int& out_H, int& out_W, int threads = 0);

// The same into the caller's memory of H*W*3 bytes. Throws if the image has another size.
void decode_to(const uint8_t* blob, size_t len, int H, int W, uint8_t* rgb, int threads = 0);

// For callers with their own workers: stripes(blob, len) bands of rows can be decoded apart from each other.
int stripes(const uint8_t* blob, size_t len);
std::vector<uint8_t> decode_stripe(const uint8_t* blob, size_t len, int k, int& y0, int& rows, int& out_W);

} // namespace codec_ll
