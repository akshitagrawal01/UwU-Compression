#pragma once
// The payload formats a .uwu file can carry, recognised by their first four bytes. This is the only place
// outside the codecs themselves that knows those bytes and where each header keeps the image size.
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace codec_payload {

enum class Kind { Unknown = 0, V6 = 1, LL = 2, HBD = 3, Jpeg = 4 }; // same numbers as UWU_PAYLOAD_*

inline Kind kind(const uint8_t* p, size_t n) {
    static const struct { char magic[5]; Kind k; } TABLE[] = {
        {"V6F4", Kind::V6},
        {"LLF7", Kind::LL},
        {"UHB1", Kind::HBD},
        {"LLJ3", Kind::Jpeg},
    };
    if (p && n >= 4) for (const auto& t : TABLE) if (std::memcmp(p, t.magic, 4) == 0) return t.k;
    return Kind::Unknown;
}

// Image size from the payload header, so that a wrong size is refused before anything is allocated.
inline bool dims(const uint8_t* p, size_t n, uint32_t& W, uint32_t& H) {
    auto u16 = [&](size_t o) { return uint32_t(p[o]) | (uint32_t(p[o + 1]) << 8); };
    auto u32 = [&](size_t o) { return u16(o) | (u16(o + 2) << 16); };
    if (n < 16) return false;
    switch (kind(p, n)) {
        case Kind::V6: W = u16(4); H = u16(6); return true;
        case Kind::LL:
        case Kind::HBD: H = u32(8); W = u32(12); return true;
        default: return false;
    }
}

} // namespace codec_payload
