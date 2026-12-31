// Damages .uwu files in memory and decodes them; build with sanitizers.  asan_fuzz <count per seed> <folder with *.uwu>
#include "codec_any.hpp"
#include "codec_box.hpp"
#include "codec_crc.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

// Makes the checksums fit again, so that the damage reaches the decoders.
void repair(std::vector<uint8_t>& b) {
    using namespace codec_box;
    for (size_t pos = HEADER_BYTES; pos + CHUNK_HEADER_BYTES <= b.size();) {
        const size_t size = std::min<size_t>(get_u32(&b[pos + 4]), b.size() - pos - CHUNK_HEADER_BYTES);
        const uint32_t c = codec_crc::crc32(b.data() + pos + CHUNK_HEADER_BYTES, size, codec_crc::crc32(&b[pos], 8, codec_crc::crc32(b.data(), HEADER_BYTES)));
        for (size_t i = 0; i < 4; ++i) b[pos + 8 + i] = uint8_t(c >> (8 * i));
        pos += CHUNK_HEADER_BYTES + size;
    }
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    const int n = std::atoi(argv[1]);
    std::mt19937 rnd(1234);
    long ok = 0, refused = 0;
    for (const auto& e : std::filesystem::directory_iterator(argv[2])) {
        if (e.path().extension() != ".uwu") continue;
        std::ifstream f(e.path(), std::ios::binary);
        const std::vector<uint8_t> good((std::istreambuf_iterator<char>(f)), {});
        for (int i = 0; i < n; ++i) {
            std::vector<uint8_t> b = good;
            const int kind = int(rnd() % 4);
            if (kind == 0) b.resize(rnd() % b.size());
            else for (unsigned k = 0; k < 1 + rnd() % 4; ++k) b[rnd() % (kind == 1 ? std::min<size_t>(b.size(), 96) : b.size())] = uint8_t(rnd());
            if (i % 8) repair(b);
            b.shrink_to_fit();
            auto run = [&](auto&& fn) {
                uwu_image im{};
                im.struct_size = sizeof im;
                try { fn(im); ++ok; } catch (const std::exception&) { ++refused; }
                std::free(im.pixels);
            };
            run([&](uwu_image& im) { codec_any::decode(b.data(), b.size(), 0, 1 << 18, i & 1 ? UWU_DECODE_RGBA | UWU_DECODE_8BIT : 0, im); });
            run([&](uwu_image& im) { codec_any::decode_region(b.data(), b.size(), 3, 5, 30, 20, 1 << 18, 0, im); });
            run([&](uwu_image& im) { codec_any::decode_preview(b.data(), b.size(), 0, im); });
            run([&](uwu_image& im) { codec_any::Player p(b.data(), b.size(), 1 << 18, 0); for (int k = 0; k < 8 && p.next(im); ++k) { std::free(im.pixels); im.pixels = nullptr; } });
        }
        std::printf("%s done\n", e.path().filename().string().c_str());
        std::fflush(stdout);
    }
    if (ok + refused == 0) { std::printf("no .uwu files in %s\n", argv[2]); return 1; }
    std::printf("%ld decoded, %ld refused, no sanitizer reports\n", ok, refused);
}
