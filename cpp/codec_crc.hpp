#pragma once
// CRC-32 as in PNG, zip and zlib.
#include <array>
#include <cstddef>
#include <cstdint>

namespace codec_crc {

// `before` is the CRC of the data that comes first, to go on from there.
inline uint32_t crc32(const uint8_t* p, size_t n, uint32_t before = 0) {
    static const auto T = [] {
        std::array<std::array<uint32_t, 256>, 8> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
            t[0][i] = c;
        }
        for (size_t s = 1; s < 8; ++s) for (size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 255];
        return t;
    }();
    uint32_t c = ~before;
    for (; n >= 8; n -= 8, p += 8) {
        c ^= uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        c = T[7][c & 255] ^ T[6][(c >> 8) & 255] ^ T[5][(c >> 16) & 255] ^ T[4][c >> 24] ^ T[3][p[4]] ^ T[2][p[5]] ^ T[1][p[6]] ^ T[0][p[7]];
    }
    for (; n; --n, ++p) c = (c >> 8) ^ T[0][(c ^ *p) & 255];
    return ~c;
}

} // namespace codec_crc
