#pragma once

#include <cstdint>
#include <vector>

namespace codec6 {

// Coding tools a stream may use. They are written to its header, so a build that leaves some out
// (V6_CONSERVATIVE_ONLY) refuses the files it cannot decode with a clear error.
enum Tool : uint16_t {
    TOOL_C444     = 1 << 0,   // full-resolution chroma
    TOOL_LOSSLESS = 1 << 1,   // the payload is a codec_ll stream
    TOOL_AQ       = 1 << 2,   // quantizer step per 64x64 luma block
    TOOL_CDEF     = 1 << 3,   // directional deringing filter
    TOOL_ALF      = 1 << 4,   // adaptive Wiener filter
    TOOL_BT       = 1 << 5,   // binary splits
    TOOL_MTS      = 1 << 6,   // DST-VII transforms
    TOOL_WPP      = 1 << 7,   // wavefront rows with context hand-over
    TOOL_SCC      = 1 << 8,   // block copy and palette for screen content
    TOOL_FINE     = 1 << 9,   // cubic interpolation and edge blending in the intra prediction
};
constexpr uint16_t ALL_TOOLS = 0x3FF;
constexpr uint16_t CONSERVATIVE_TOOLS = TOOL_C444 | TOOL_LOSSLESS | TOOL_AQ | TOOL_CDEF;
#if defined(V6_CONSERVATIVE_ONLY)
constexpr uint16_t BUILD_TOOLS = CONSERVATIVE_TOOLS;
#else
constexpr uint16_t BUILD_TOOLS = ALL_TOOLS;
#endif

struct EncodeOptions {
    bool psnr = false;         // tune for lowest pixel error instead of visual quality
    bool fast = false;         // no binary splits, 8x8 smallest blocks
    bool realtime = false;     // like fast, also without DST-VII and the Wiener filter
    bool conservative = false; // use CONSERVATIVE_TOOLS only
    int c444 = -1;             // -1 = auto (screen content), 0 = 4:2:0, 1 = 4:4:4
    int threads = 0;           // 0 = auto (up to 8)
    bool recon = false;        // also return the decoded image
    uint16_t tools = ALL_TOOLS; // tools the encoder may use
};

struct EncodeResult {
    std::vector<uint8_t> data;
    std::vector<uint8_t> recon_rgb; // H * W * 3 uint8, only with EncodeOptions::recon
    bool is_ll = false;
    int H = 0;
    int W = 0;
};

EncodeResult encode(const uint8_t* rgb, int H, int W, double Q, const EncodeOptions& opt = {});

// Returns H * W * 3 bytes. Throws std::invalid_argument on data this build cannot decode.
// threads bounds the workers (0 = up to 8); like in the encoder it never changes the result.
std::vector<uint8_t> decode(const uint8_t* blob, size_t len, int& out_H, int& out_W, int threads = 0);

} // namespace codec6
