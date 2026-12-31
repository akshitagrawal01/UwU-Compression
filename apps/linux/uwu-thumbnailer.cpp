// uwu-thumbnailer input.uwu output.png size
// Used by file managers. One program without dependencies, because many run thumbnailers in a sandbox that sees
// only /usr. Keeps transparency and turns the picture upright.
#include "uwu_any.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
#include "stb_image_write.h"

namespace {

constexpr uint32_t kFlags = UWU_DECODE_8BIT | UWU_DECODE_RGBA | UWU_DECODE_UNTRUSTED;
constexpr uint64_t kMaxPixels = 64000000;  // these files are opened without anybody asking for it
constexpr std::streamoff kMaxFileBytes = 256 << 20;

struct Picture {
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;
};

// Each output pixel is the average of the source pixels that it covers. Colours count by their opacity.
Picture shrink(const uint8_t* src, int w, int h, int max_size) {
    Picture out;
    const double scale = std::min(1.0, double(max_size) / std::max(w, h));
    out.w = std::max(1, int(w * scale + 0.5));
    out.h = std::max(1, int(h * scale + 0.5));
    out.rgba.resize(size_t(out.w) * out.h * 4);
    for (int y = 0; y < out.h; ++y) {
        const int y0 = int(int64_t(y) * h / out.h), y1 = std::max(y0 + 1, int(int64_t(y + 1) * h / out.h));
        for (int x = 0; x < out.w; ++x) {
            const int x0 = int(int64_t(x) * w / out.w), x1 = std::max(x0 + 1, int(int64_t(x + 1) * w / out.w));
            uint64_t sum[3] = {}, alpha = 0;
            for (int sy = y0; sy < y1; ++sy) {
                const uint8_t* p = src + (size_t(sy) * w + x0) * 4;
                for (int sx = x0; sx < x1; ++sx, p += 4) {
                    for (int c = 0; c < 3; ++c) sum[c] += uint64_t(p[c]) * p[3];
                    alpha += p[3];
                }
            }
            uint8_t* d = &out.rgba[(size_t(y) * out.w + x) * 4];
            for (int c = 0; c < 3; ++c) d[c] = alpha ? uint8_t((sum[c] + alpha / 2) / alpha) : 0;
            const uint64_t n = uint64_t(y1 - y0) * uint64_t(x1 - x0);
            d[3] = uint8_t((alpha + n / 2) / n);
        }
    }
    return out;
}

Picture upright(const Picture& in, int orientation) {
    if (orientation < 2 || orientation > 8) return in;
    const bool swap = orientation >= 5;
    Picture out;
    out.w = swap ? in.h : in.w;
    out.h = swap ? in.w : in.h;
    out.rgba.resize(in.rgba.size());
    for (int y = 0; y < out.h; ++y) {
        for (int x = 0; x < out.w; ++x) {
            int sx = swap ? y : x, sy = swap ? x : y;
            if (orientation == 2 || orientation == 3 || orientation == 7 || orientation == 8) sx = in.w - 1 - sx;
            if (orientation == 3 || orientation == 4 || orientation == 6 || orientation == 7) sy = in.h - 1 - sy;
            std::memcpy(&out.rgba[(size_t(y) * out.w + x) * 4], &in.rgba[(size_t(sy) * in.w + sx) * 4], 4);
        }
    }
    return out;
}

int run(int argc, char** argv) {
    const int size = argc == 4 ? std::atoi(argv[3]) : 0;
    if (size < 1 || size > 4096) {
        std::fprintf(stderr, "Usage: uwu-thumbnailer input.uwu output.png size\n");
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary | std::ios::ate);
    const std::streamoff length = in ? std::streamoff(in.tellg()) : -1;
    if (length < 0 || length > kMaxFileBytes) {
        std::fprintf(stderr, "uwu-thumbnailer: cannot read the file, or it is too large\n");
        return 1;
    }
    std::vector<uint8_t> file(static_cast<size_t>(length));
    in.seekg(0);
    if (length > 0 && !in.read(reinterpret_cast<char*>(file.data()), length)) return 1;

    uwu_image img{};
    img.struct_size = sizeof(img);
    // The small preview stored in some files is much faster, if it is large enough.
    bool ok = uwu_decode_preview_c(file.data(), file.size(), kFlags, &img) == 0;
    if (ok && std::max(img.width, img.height) < std::min(size, std::max(img.full_width, img.full_height))) {
        codec_free(img.pixels);
        ok = false;
    }
    if (!ok) {
        img = {};
        img.struct_size = sizeof(img);
        if (uwu_decode_any_c(file.data(), file.size(), 0, kMaxPixels, kFlags, &img) != 0) {
            std::fprintf(stderr, "uwu-thumbnailer: %s\n", codec_last_error());
            return 1;
        }
    }
    const Picture out = upright(shrink(img.pixels, img.width, img.height, size), img.orientation);
    codec_free(img.pixels);
    if (!stbi_write_png(argv[2], out.w, out.h, 4, out.rgba.data(), out.w * 4)) {
        std::fprintf(stderr, "uwu-thumbnailer: cannot write the thumbnail\n");
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "uwu-thumbnailer: %s\n", e.what());
        return 1;
    }
}
