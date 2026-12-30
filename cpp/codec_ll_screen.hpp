#pragma once
// Screenshot model of the lossless codec: LZ search, palettes, adaptive binary coder.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_ll::screen {

// Returns an empty vector if the image has more than 4096 colours.
std::vector<uint8_t> encode_palette(const uint8_t* rgb, int H, int W);
std::vector<uint8_t> encode_true_colour(const uint8_t* rgb, int H, int W);
// Decodes the output of either function. Returns 0, or an error number for damaged data.
int decode(const uint8_t* body, size_t blen, int H, int W, std::vector<uint8_t>& rgb);

} // namespace codec_ll::screen
