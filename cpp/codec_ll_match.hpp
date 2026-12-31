#pragma once
// Lossless model for screenshots with photographic parts. One stripe is coded by enc_stripe / dec_stripe.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_ll::match {

constexpr uint64_t MAX_PIXELS = uint64_t(1) << 25; // all rows stay in memory

// Codes rows y0..y1 of a tightly packed RGB image. rct: 0..10
std::vector<uint8_t> enc_stripe(const uint8_t* rgb, int W, int y0, int y1, int rct);
// Returns false for damaged data. Never reads outside buf[0..len).
bool dec_stripe(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, int rct);

} // namespace codec_ll::match
