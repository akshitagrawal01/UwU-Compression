#pragma once
// Photo model of the lossless codec. One stripe is coded by enc_stripe / dec_stripe.
#include <cstddef>
#include <cstdint>
#include <vector>

namespace codec_ll::photo {

struct Mode {
    int rct = 1;         // colour transform, 0..NUM_RCT-1
    bool memory = true;  // remember the colours that came with a colour (helps drawings and processed photos)
};

// Codes rows y0..y1 of a tightly packed RGB image.
std::vector<uint8_t> enc_stripe(const uint8_t* rgb, int W, int y0, int y1, const Mode& m);
// Returns false for damaged data. Never reads outside buf[0..len).
bool dec_stripe(const uint8_t* buf, size_t len, uint8_t* rgb, int W, int y0, int y1, const Mode& m);

} // namespace codec_ll::photo
