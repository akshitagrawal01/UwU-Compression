#pragma once
// Photo model of the lossless codec. One stripe is coded by enc_stripe / dec_stripe.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_ll::photo {

constexpr int NUM_RCT = 11;

enum class Kind : uint8_t {
    Full,  // best compression
    Fast,  // fewer predictors and tables
    Match, // Full plus a search for repeated areas, for screenshots
};
constexpr uint64_t MAX_MATCH_PIXELS = uint64_t(1) << 25; // Match keeps all rows in memory

struct Mode {
    Kind kind = Kind::Full;
    int rct = 1; // 0..NUM_RCT-1
};

// Codes rows y0..y1 of a tightly packed RGB image.
std::vector<uint8_t> enc_stripe(const uint8_t* rgb, int W, int y0, int y1, const Mode& m);
// Returns false for damaged data. Never reads outside buf[0..len).
bool dec_stripe(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, const Mode& m);

} // namespace codec_ll::photo
