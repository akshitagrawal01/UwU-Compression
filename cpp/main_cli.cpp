// Command line tool: codec_cli --help
#include "codec_any.hpp"
#include "codec_box.hpp"
#include "uwu_version.h"

#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_ONLY_PNM
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#if defined(_MSC_VER)
#pragma comment(lib, "shell32.lib")
#endif
#endif

namespace {

constexpr const char* VERSION = UWU_VERSION;
using Bytes = std::vector<uint8_t>;

std::string lower_ext(const std::string& path) {
    const auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return ext;
}

bool is_jpeg(const Bytes& b) { return b.size() > 3 && b[0] == 0xFF && b[1] == 0xD8; }

// All text in this program is UTF-8, also on Windows, so that every file name works.
std::filesystem::path file_path(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }

Bytes read_file(const std::string& path) {
    std::ifstream f(file_path(path), std::ios::binary | std::ios::ate);
    if (!f) throw std::runtime_error("Cannot open " + path);
    const auto n = f.tellg();
    Bytes b(static_cast<size_t>(std::max<std::streamoff>(0, n)));
    f.seekg(0);
    if (!b.empty() && !f.read(reinterpret_cast<char*>(b.data()), std::streamsize(b.size()))) throw std::runtime_error("Cannot read " + path);
    return b;
}

void write_file(const std::string& path, const uint8_t* p, size_t n) {
    std::ofstream f(file_path(path), std::ios::binary);
    if (!f || (n && !f.write(reinterpret_cast<const char*>(p), std::streamsize(n))) || !f.flush())
        throw std::runtime_error("Cannot write " + path);
}
void write_file(const std::string& path, const Bytes& b) { write_file(path, b.data(), b.size()); }

double seconds_since(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

// ---------------------------------------------------------------------------------------------------
// Input images and their metadata

struct Picture {
    int W = 0, H = 0, channels = 3, depth = 8;
    Bytes px8;
    std::vector<uint16_t> px16;
    Bytes icc, exif, xmp, cicp, mdcv, clli;
    const void* data() const { return depth > 8 ? static_cast<const void*>(px16.data()) : px8.data(); }
};

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// mDCV and cLLI: PNG stores big-endian numbers, .uwu the same fields little-endian
void swap_fields(Bytes& b, size_t n16) {
    for (size_t i = 0; i < n16; ++i) std::swap(b[i * 2], b[i * 2 + 1]);
    for (size_t i = n16 * 2; i + 4 <= b.size(); i += 4) { std::swap(b[i], b[i + 3]); std::swap(b[i + 1], b[i + 2]); }
}

void read_png_metadata(const Bytes& f, Picture& pic) {
    for (size_t pos = 8; pos + 12 <= f.size();) {
        const size_t n = be32(&f[pos]);
        if (n > f.size() - pos - 12) return;
        const std::string name(reinterpret_cast<const char*>(&f[pos + 4]), 4);
        const uint8_t* d = f.data() + pos + 8;
        if (name == "IEND") return;
        if (name == "cICP" && n == 4) pic.cicp.assign(d, d + n);
        else if (name == "eXIf") pic.exif.assign(d, d + n);
        else if (name == "mDCV" && n == 24) { pic.mdcv.assign(d, d + n); swap_fields(pic.mdcv, 8); }
        else if (name == "cLLI" && n == 8) { pic.clli.assign(d, d + n); swap_fields(pic.clli, 0); }
        else if (name == "iCCP") {
            const uint8_t* z = static_cast<const uint8_t*>(std::memchr(d, 0, std::min<size_t>(n, 80)));
            if (z && size_t(z - d) + 2 < n) {
                int got = 0;
                char* p = stbi_zlib_decode_malloc(reinterpret_cast<const char*>(z + 2), int(n - size_t(z - d) - 2), &got);
                if (p) pic.icc.assign(p, p + got);
                stbi_image_free(p);
            }
        }
        pos += n + 12;
    }
}

// Binary PGM (P5) and PPM (P6), maximum value up to 65535
Picture read_pnm(const Bytes& f) {
    size_t pos = 2;
    auto number = [&]() {
        while (pos < f.size() && (std::isspace(f[pos]) || f[pos] == '#')) {
            if (f[pos] == '#') while (pos < f.size() && f[pos] != '\n') ++pos;
            else ++pos;
        }
        int v = 0, digits = 0;
        for (; pos < f.size() && std::isdigit(f[pos]) && digits < 7; ++pos, ++digits) v = v * 10 + (f[pos] - '0');
        if (!digits) throw std::runtime_error("Bad PNM header");
        return v;
    };
    Picture p;
    p.channels = f[1] == '6' ? 3 : 1;
    p.W = number();
    p.H = number();
    const int maxv = number();
    ++pos;
    if (p.W <= 0 || p.H <= 0 || p.W > 65535 || p.H > 65535 || maxv < 255 || maxv > 65535) throw std::runtime_error("Unsupported PNM image");
    const size_t n = size_t(p.W) * size_t(p.H) * size_t(p.channels), bytes = maxv > 255 ? n * 2 : n;
    if (pos > f.size() || f.size() - pos < bytes) throw std::runtime_error("The PNM file is truncated");
    const uint8_t* d = f.data() + pos;
    if (maxv == 255) { p.px8.assign(d, d + n); return p; }
    while ((1 << p.depth) <= maxv) ++p.depth;
    p.px16.resize(n);
    for (size_t i = 0; i < n; ++i) p.px16[i] = uint16_t(d[i * 2] << 8 | d[i * 2 + 1]);
    return p;
}

Picture load_picture(const std::string& path, bool lossless) {
    const Bytes f = read_file(path);
    Picture p;
    if (f.size() > 8 && f[0] == 'P' && (f[1] == '5' || f[1] == '6')) {
        p = read_pnm(f);
    } else {
        const int n = int(std::min<size_t>(f.size(), 0x7FFFFFFF));
        const bool png = f.size() > 8 && std::memcmp(f.data(), "\x89PNG", 4) == 0;
        if (stbi_is_16_bit_from_memory(f.data(), n)) {
            p.depth = 16;
            stbi_us* d = stbi_load_16_from_memory(f.data(), n, &p.W, &p.H, &p.channels, 0);
            if (d) p.px16.assign(d, d + size_t(p.W) * size_t(p.H) * size_t(p.channels));
            stbi_image_free(d);
        } else {
            stbi_uc* d = stbi_load_from_memory(f.data(), n, &p.W, &p.H, &p.channels, 0);
            if (d) p.px8.assign(d, d + size_t(p.W) * size_t(p.H) * size_t(p.channels));
            stbi_image_free(d);
        }
        if (p.px8.empty() && p.px16.empty()) {
            const char* why = stbi_failure_reason();
            throw std::runtime_error("Cannot load " + path + ": " + (why ? why : "unknown format"));
        }
        if (png) read_png_metadata(f, p);
        if (is_jpeg(f)) {
            auto j = codec_box::read_jpeg(f.data(), f.size());
            p.icc = std::move(j.icc);
            p.exif = std::move(j.exif);
            p.xmp = std::move(j.xmp);
        }
    }
    if (p.depth > 8 && !lossless) {
        std::cerr << "Note: lossy mode stores 8 bits per sample; use --lossless to keep all " << p.depth << ".\n";
        const uint32_t m = (1u << p.depth) - 1;
        p.px8.resize(p.px16.size());
        for (size_t i = 0; i < p.px16.size(); ++i) p.px8[i] = uint8_t((p.px16[i] * 255u + m / 2) / m);
        p.px16.clear();
        p.depth = 8;
    }
    return p;
}

// ---------------------------------------------------------------------------------------------------
// Output images

struct Image {
    uwu_image i{};
    Image() { i.struct_size = sizeof i; }
    ~Image() { std::free(i.pixels); }
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
};

void png_chunk(Bytes& f, const char* name, const Bytes& data) {
    auto be = [&](uint32_t v) { for (int s = 24; s >= 0; s -= 8) f.push_back(uint8_t(v >> s)); };
    be(uint32_t(data.size()));
    const size_t at = f.size();
    f.insert(f.end(), name, name + 4);
    f.insert(f.end(), data.begin(), data.end());
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = at; i < f.size(); ++i) {
        crc ^= f[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    be(~crc);
}

Bytes deflate(const Bytes& raw) {
    if (raw.size() > 0x7FFFFFFF) throw std::runtime_error("The image is too large for the PNG writer");
    int n = 0;
    unsigned char* z = stbi_zlib_compress(const_cast<unsigned char*>(raw.data()), int(raw.size()), &n, 8);
    if (!z) throw std::bad_alloc();
    Bytes out(z, z + n);
    STBIW_FREE(z);
    return out;
}

void save_png(const std::string& path, const uwu_image& im, const codec_box::File* meta) {
    const int bytes = im.bit_depth > 8 ? 2 : 1;
    const size_t bpp = size_t(im.channels) * size_t(bytes), row = size_t(im.width) * bpp;
    static const uint8_t TYPES[5] = {0, 0, 4, 2, 6};
    Bytes f = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}, head;
    for (int v : {im.width, im.height}) for (int s = 24; s >= 0; s -= 8) head.push_back(uint8_t(v >> s));
    head.insert(head.end(), {uint8_t(bytes * 8), TYPES[im.channels], 0, 0, 0});
    png_chunk(f, "IHDR", head);
    if (meta) {
        auto get = [&](const char* name) { const auto* c = meta->find(name); return c ? Bytes(c->v.data, c->v.data + c->v.size) : Bytes(); };
        Bytes b = get("cicp");
        if (b.size() == 4) { b[2] = 0; png_chunk(f, "cICP", b); } // PNG pixels are RGB: matrix 0
        b = get("mdcv");
        if (b.size() == 24) { swap_fields(b, 8); png_chunk(f, "mDCV", b); }
        b = get("clli");
        if (b.size() == 8) { swap_fields(b, 0); png_chunk(f, "cLLI", b); }
        b = get("iccp");
        if (!b.empty()) {
            Bytes z = {'i', 'c', 'c', 0, 0};
            const Bytes d = deflate(b);
            z.insert(z.end(), d.begin(), d.end());
            png_chunk(f, "iCCP", z);
        }
        b = get("exif");
        if (!b.empty()) png_chunk(f, "eXIf", b);
    }
    // 10-bit data is stretched to 16 bits; depths of 16 stay exact
    const uint32_t maxv = (1u << im.bit_depth) - 1;
    Bytes cur(row), prev(row, 0), raw, best(row), line(row);
    raw.reserve((row + 1) * size_t(im.height));
    for (int y = 0; y < im.height; ++y) {
        const uint8_t* s = im.pixels + size_t(y) * size_t(im.stride);
        if (bytes == 1) std::memcpy(cur.data(), s, row);
        else for (size_t i = 0; i < row / 2; ++i) {
            uint16_t v;
            std::memcpy(&v, s + i * 2, 2);
            const uint32_t w = maxv == 65535 ? v : (uint32_t(v) * 65535u + maxv / 2) / maxv;
            cur[i * 2] = uint8_t(w >> 8);
            cur[i * 2 + 1] = uint8_t(w);
        }
        uint64_t best_cost = UINT64_MAX;
        int best_type = 0;
        for (int t = 0; t < 5; ++t) {
            uint64_t cost = 0;
            for (size_t i = 0; i < row; ++i) {
                const int a = i >= bpp ? cur[i - bpp] : 0, b = prev[i], c = i >= bpp ? prev[i - bpp] : 0;
                int p = 0;
                if (t == 1) p = a;
                else if (t == 2) p = b;
                else if (t == 3) p = (a + b) / 2;
                else if (t == 4) {
                    const int q = a + b - c, pa = std::abs(q - a), pb = std::abs(q - b), pc = std::abs(q - c);
                    p = pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
                }
                line[i] = uint8_t(cur[i] - p);
                cost += uint64_t(std::abs(int(int8_t(line[i]))));
            }
            if (cost < best_cost) { best_cost = cost; best_type = t; best.swap(line); }
        }
        raw.push_back(uint8_t(best_type));
        raw.insert(raw.end(), best.begin(), best.end());
        prev.swap(cur);
    }
    png_chunk(f, "IDAT", deflate(raw));
    png_chunk(f, "IEND", {});
    write_file(path, f);
}

// Which pixel layout the output format can hold
uint32_t decode_flags_for(const std::string& ext, const uwu_image& info, bool force8) {
    const bool gray = info.channels <= 2;
    if (ext == ".png") return force8 ? UWU_DECODE_8BIT : 0;
    if (ext == ".pgm" || ext == ".ppm") {
        if (gray != (ext == ".pgm") && ext == ".pgm") throw std::runtime_error("A colour image needs .ppm");
        return (force8 ? UWU_DECODE_8BIT : 0) | (ext == ".ppm" ? UWU_DECODE_RGB : 0);
    }
    if (ext == ".tga" || ext == ".bmp") return UWU_DECODE_8BIT | (info.flags & UWU_HAS_ALPHA ? UWU_DECODE_RGBA : UWU_DECODE_RGB);
    if (ext == ".jpg" || ext == ".jpeg") return UWU_DECODE_8BIT | UWU_DECODE_RGB;
    throw std::runtime_error("Unsupported output format '" + ext + "' (use .png, .ppm, .pgm, .bmp, .tga or .jpg)");
}

void save_picture(const std::string& path, const uwu_image& im, const codec_box::File* meta) {
    const std::string ext = lower_ext(path);
    if (ext == ".png") return save_png(path, im, meta);
    if (ext == ".ppm" || ext == ".pgm") {
        const std::string head = (im.channels == 3 ? "P6\n" : "P5\n") + std::to_string(im.width) + " " + std::to_string(im.height) + "\n" +
                                 std::to_string((1 << im.bit_depth) - 1) + "\n";
        Bytes f(head.begin(), head.end());
        const size_t step = im.channels == 2 ? 2 : 1, n = size_t(im.width) * size_t(im.height) * size_t(im.channels);
        for (size_t i = 0; i < n; i += step) { // gray+alpha: the alpha is dropped
            if (im.bit_depth == 8) { f.push_back(im.pixels[i]); continue; }
            uint16_t v;
            std::memcpy(&v, im.pixels + i * 2, 2);
            f.push_back(uint8_t(v >> 8));
            f.push_back(uint8_t(v));
        }
        return write_file(path, f);
    }
    Bytes f;
    auto put = [](void* to, void* data, int n) {
        const auto* p = static_cast<const uint8_t*>(data);
        static_cast<Bytes*>(to)->insert(static_cast<Bytes*>(to)->end(), p, p + n);
    };
    int ok = 0;
    if (ext == ".bmp") ok = stbi_write_bmp_to_func(put, &f, im.width, im.height, im.channels, im.pixels);
    else if (ext == ".tga") ok = stbi_write_tga_to_func(put, &f, im.width, im.height, im.channels, im.pixels);
    else ok = stbi_write_jpg_to_func(put, &f, im.width, im.height, im.channels, im.pixels, 92);
    if (!ok) throw std::runtime_error("Cannot write " + path);
    write_file(path, f);
}

// ---------------------------------------------------------------------------------------------------
// Commands

struct Args {
    std::vector<std::string> plain;
    uwu_encode_params p{};
    std::string advanced;
    Bytes icc, exif;
    int frame = 0, delay = 100;
    bool strip = false, force8 = false;
};

int to_int(const std::string& s, const char* what) {
    size_t used = 0;
    int v = 0;
    try { v = std::stoi(s, &used); } catch (const std::exception&) { used = 0; }
    if (used == 0 || used != s.size()) throw std::invalid_argument(std::string("Bad number for ") + what + ": " + s);
    return v;
}

Args parse_args(const std::vector<std::string>& argv) {
    Args a;
    a.p.struct_size = sizeof a.p;
    for (size_t i = 2; i < argv.size(); ++i) {
        const std::string s = argv[i];
        auto value = [&]() -> std::string {
            if (i + 1 >= argv.size()) throw std::invalid_argument("Missing value for " + s);
            return argv[++i];
        };
        if (s.rfind("--", 0) != 0) a.plain.push_back(s);
        else if (s == "--lossless") a.p.lossless = 1;
        else if (s == "--fast") a.p.preset = UWU_PRESET_FAST;
        else if (s == "--realtime") a.p.preset = UWU_PRESET_REALTIME;
        else if (s == "--psnr") a.p.tune = 1;
        else if (s == "--verify") a.p.verify = 1;
        else if (s == "--threads") a.p.threads = to_int(value(), "--threads");
        else if (s == "--tile") a.p.tile_size = to_int(value(), "--tile");
        else if (s == "--preview") a.p.preview = to_int(value(), "--preview");
        else if (s == "--advanced") a.advanced = value();
        else if (s == "--icc") a.icc = read_file(value());
        else if (s == "--exif") a.exif = read_file(value());
        else if (s == "--strip") a.strip = true;
        else if (s == "--cicp") {
            const std::string v = value();
            int c[4];
            char extra;
            if (std::sscanf(v.c_str(), "%d/%d/%d/%d%c", &c[0], &c[1], &c[2], &c[3], &extra) != 4) throw std::invalid_argument("--cicp needs P/T/M/R, for example 9/16/0/1");
            for (int k = 0; k < 4; ++k) {
                if (c[k] < 0 || c[k] > 255) throw std::invalid_argument("--cicp values are 0 to 255");
                a.p.cicp[k] = uint8_t(c[k]);
            }
            a.p.has_cicp = 1;
        }
        else if (s == "--frame") a.frame = to_int(value(), "--frame");
        else if (s == "--delay") a.delay = to_int(value(), "--delay");
        else if (s == "--loop") a.p.loop_count = to_int(value(), "--loop");
        else if (s == "--8bit") a.force8 = true;
        else throw std::invalid_argument("Unknown option " + s);
    }
    if (!a.advanced.empty()) a.p.advanced = a.advanced.c_str();
    return a;
}

void set_picture(uwu_encode_params& p, const Picture& pic, const Args& a) {
    p.width = pic.W;
    p.height = pic.H;
    p.channels = pic.channels;
    p.bit_depth = pic.depth;
    if (!a.strip) {
        p.icc = pic.icc.data(); p.icc_size = pic.icc.size();
        p.exif = pic.exif.data(); p.exif_size = pic.exif.size();
        p.xmp = pic.xmp.data(); p.xmp_size = pic.xmp.size();
        if (!pic.mdcv.empty()) p.mdcv = pic.mdcv.data();
        if (!pic.clli.empty()) p.clli = pic.clli.data();
        if (!p.has_cicp && !pic.cicp.empty()) { std::memcpy(p.cicp, pic.cicp.data(), 4); p.has_cicp = 1; }
    }
    if (!a.icc.empty()) { p.icc = a.icc.data(); p.icc_size = a.icc.size(); }
    if (!a.exif.empty()) { p.exif = a.exif.data(); p.exif_size = a.exif.size(); }
}

void cmd_encode(Args& a) {
    if (a.plain.size() < 2 || a.plain.size() > 3) throw std::invalid_argument("encode needs: input output [q]");
    if (a.plain.size() == 3) {
        char* stop = nullptr;
        a.p.q = std::strtod(a.plain[2].c_str(), &stop);
        if (*stop || !(a.p.q > 0)) throw std::invalid_argument("Bad q: " + a.plain[2]);
    }
    auto t = std::chrono::steady_clock::now();
    if (a.p.lossless) {
        const Bytes jpg = read_file(a.plain[0]);
        if (is_jpeg(jpg)) { // the exact file is kept
            const Bytes out = codec_any::pack_jpeg(jpg.data(), jpg.size());
            write_file(a.plain[1], out);
            std::cout << "Packed JPEG: " << jpg.size() << " -> " << out.size() << " B in " << seconds_since(t) << " s\n";
            return;
        }
    }
    const Picture pic = load_picture(a.plain[0], a.p.lossless != 0);
    set_picture(a.p, pic, a);
    t = std::chrono::steady_clock::now();
    const Bytes out = codec_any::encode(a.p, pic.data());
    const double dt = seconds_since(t);
    write_file(a.plain[1], out);
    std::cout << (a.p.lossless ? "Lossless: " : "Lossy: ") << pic.W << "x" << pic.H << "x" << pic.channels << " " << pic.depth
              << "-bit -> " << out.size() << " B in " << dt << " s\n";
}

void cmd_anim(Args& a) {
    if (a.plain.size() < 3) throw std::invalid_argument("anim needs: output frame1 frame2 ...");
    Picture all;
    for (size_t i = 1; i < a.plain.size(); ++i) {
        Picture p = load_picture(a.plain[i], false);
        if (i == 1) { all = std::move(p); continue; }
        if (p.W != all.W || p.H != all.H || p.channels != all.channels) throw std::runtime_error("All frames need the same size and channels: " + a.plain[i]);
        all.px8.insert(all.px8.end(), p.px8.begin(), p.px8.end());
    }
    const std::vector<int32_t> delays(a.plain.size() - 1, a.delay);
    set_picture(a.p, all, a);
    a.p.frame_count = int(delays.size());
    a.p.durations_ms = delays.data();
    const auto t = std::chrono::steady_clock::now();
    const Bytes out = codec_any::encode(a.p, all.data());
    write_file(a.plain[0], out);
    std::cout << "Animation: " << delays.size() << " frames -> " << out.size() << " B in " << seconds_since(t) << " s\n";
}

void cmd_decode(const Args& a, bool region) {
    const size_t want = region ? 6 : 2;
    if (a.plain.size() != want) throw std::invalid_argument(region ? "region needs: input output x y width height" : "decode needs: input output");
    const Bytes f = read_file(a.plain[0]);
    const std::string ext = lower_ext(a.plain[1]);
    const auto t = std::chrono::steady_clock::now();
    Image info, im;
    codec_any::info(f.data(), f.size(), info.i);
    if (!region && info.i.payload == UWU_PAYLOAD_JPEG && (ext == ".jpg" || ext == ".jpeg")) {
        const Bytes jpg = codec_any::unpack_jpeg(f.data(), f.size());
        write_file(a.plain[1], jpg);
        std::cout << "Original JPEG restored: " << jpg.size() << " B in " << seconds_since(t) << " s\n";
        return;
    }
    const uint32_t flags = decode_flags_for(ext, info.i, a.force8);
    if (region) {
        int v[4];
        for (size_t i = 0; i < 4; ++i) v[i] = to_int(a.plain[i + 2], "region");
        codec_any::decode_region(f.data(), f.size(), v[0], v[1], v[2], v[3], 0, flags, im.i);
    } else {
        codec_any::decode(f.data(), f.size(), a.frame, 0, flags, im.i);
    }
    const double dt = seconds_since(t);
    const auto meta = codec_box::parse(f.data(), f.size());
    save_picture(a.plain[1], im.i, &meta);
    std::cout << "Decoded " << im.i.width << "x" << im.i.height << "x" << im.i.channels << " " << im.i.bit_depth << "-bit in " << dt << " s\n";
}

void cmd_preview(const Args& a) {
    if (a.plain.size() != 2) throw std::invalid_argument("preview needs: input output");
    const Bytes f = read_file(a.plain[0]);
    Image info, im;
    info.i.channels = 3;
    codec_any::decode_preview(f.data(), f.size(), decode_flags_for(lower_ext(a.plain[1]), info.i, false), im.i);
    save_picture(a.plain[1], im.i, nullptr);
    std::cout << "Preview " << im.i.width << "x" << im.i.height << " of " << im.i.full_width << "x" << im.i.full_height << "\n";
}

void cmd_info(const Args& a) {
    if (a.plain.size() != 1) throw std::invalid_argument("info needs: input");
    const Bytes f = read_file(a.plain[0]);
    Image im;
    codec_any::info(f.data(), f.size(), im.i);
    const auto& i = im.i;
    static const char* const PAYLOAD[] = {"?", "lossy", "lossless", "lossless", "packed JPEG"};
    static const char* const CHANNELS[] = {"?", "gray", "gray+alpha", "RGB", "RGBA"};
    std::cout << a.plain[0] << ": " << f.size() << " B\n  " << i.width << "x" << i.height << " " << CHANNELS[i.channels] << " "
              << i.bit_depth << "-bit, " << PAYLOAD[i.payload];
    if (i.flags & UWU_IS_TILED) std::cout << ", tiles " << i.tile_width << "x" << i.tile_height;
    if (i.flags & UWU_IS_ANIMATED) std::cout << ", " << i.frame_count << " frames, loop " << (i.loop_count ? std::to_string(i.loop_count) : "forever");
    if (i.orientation != 1) std::cout << ", orientation " << i.orientation;
    if (i.flags & UWU_HAS_CICP) std::cout << ", cicp " << int(i.cicp[0]) << "/" << int(i.cicp[1]) << "/" << int(i.cicp[2]) << "/" << int(i.cicp[3]);
    std::cout << "\n  Chunks:";
    size_t frames = 0, frame_bytes = 0;
    for (const auto& c : codec_box::parse(f.data(), f.size()).chunks) {
        if (std::memcmp(c.name, "FRAM", 4) == 0) { ++frames; frame_bytes += c.v.size; continue; }
        std::cout << " [" << c.name << "] " << c.v.size;
    }
    if (frames) std::cout << " [FRAM]x" << frames << " " << frame_bytes;
    std::cout << "\n";
}

void cmd_bench(Args& a) {
    if (a.plain.empty() || a.plain.size() > 2) throw std::invalid_argument("bench needs: input [q]");
    if (a.plain.size() == 2) a.p.q = std::strtod(a.plain[1].c_str(), nullptr);
    const Picture pic = load_picture(a.plain[0], true);
    a.strip = true;
    set_picture(a.p, pic, a);
    a.p.verify = 0;
    for (int lossless = pic.depth > 8 ? 1 : 0; lossless < 2; ++lossless) {
        for (int preset = 0; preset < (lossless ? 2 : 3); ++preset) {
            a.p.lossless = lossless;
            a.p.preset = preset;
            auto t = std::chrono::steady_clock::now();
            const Bytes out = codec_any::encode(a.p, pic.data());
            const double te = seconds_since(t);
            Image im;
            t = std::chrono::steady_clock::now();
            codec_any::decode(out.data(), out.size(), 0, 0, 0, im.i);
            const double td = seconds_since(t);
            if (lossless && std::memcmp(im.i.pixels, pic.data(), size_t(im.i.size)) != 0) throw std::runtime_error("Lossless round trip failed");
            static const char* const NAME[] = {"default", "fast", "realtime"};
            std::cout << (lossless ? "lossless " : "lossy ") << NAME[preset] << ": " << out.size() << " B, encode " << te << " s, decode " << td << " s\n";
        }
    }
}

const char* const USAGE =
    "codec_cli encode  <in.png|jpg|bmp|tga|ppm|pgm> <out.uwu> [q=12] [options]   (q: smaller = better)\n"
    "codec_cli anim    <out.uwu> <frame1.png> <frame2.png> ... [--delay ms] [--loop n] [options]\n"
    "codec_cli decode  <in.uwu> <out.png|ppm|pgm|bmp|tga|jpg> [--frame n] [--8bit]\n"
    "codec_cli region  <in.uwu> <out.png> <x> <y> <width> <height>\n"
    "codec_cli preview <in.uwu> <out.png>          (also works on the first part of a file)\n"
    "codec_cli info    <in.uwu>\n"
    "codec_cli bench   <image> [q]\n"
    "codec_cli --version\n"
    "\n"
    "Options for encode and anim:\n"
    "  --lossless        exact pixels, 8 to 16 bits; a .jpg is packed and can be restored byte for byte\n"
    "  --fast, --realtime  quicker, larger files (--realtime: lossy only)\n"
    "  --psnr            lossy: lowest pixel error instead of best visual quality\n"
    "  --tile N          independent NxN tiles (multiple of 64), for quick region decoding\n"
    "  --preview N       small preview (longest side N) at the start of the file\n"
    "  --threads N, --verify, --strip (no metadata), --icc file, --exif file\n"
    "  --cicp P/T/M/R    colour coding, for example 9/16/0/1 = BT.2020 PQ, 9/18/0/1 = BT.2020 HLG\n";

// The arguments as UTF-8. Windows hands main() text in the old ANSI code page, which loses letters.
std::vector<std::string> utf8_args(int argc, char** argv) {
#if defined(_WIN32)
    int n = 0;
    if (LPWSTR* w = CommandLineToArgvW(GetCommandLineW(), &n)) {
        std::vector<std::string> out;
        for (int i = 0; i < n; ++i) {
            std::string s(size_t(std::max(1, WideCharToMultiByte(CP_UTF8, 0, w[i], -1, nullptr, 0, nullptr, nullptr))), '\0');
            WideCharToMultiByte(CP_UTF8, 0, w[i], -1, s.data(), int(s.size()), nullptr, nullptr);
            s.pop_back(); // the final 0
            out.push_back(std::move(s));
        }
        LocalFree(w);
        return out;
    }
#endif
    return {argv, argv + argc};
}

} // namespace

int main(int argc, char** argv) {
    const auto args = utf8_args(argc, argv);
    const std::string cmd = args.size() >= 2 ? args[1] : "";
    if (cmd == "--version") {
        std::cout << "codec_cli " << VERSION << "\n";
        return 0;
    }
    if (cmd.empty() || cmd == "--help" || cmd == "-h") {
        (cmd.empty() ? std::cerr : std::cout) << USAGE;
        return cmd.empty() ? 1 : 0;
    }
    try {
        Args a = parse_args(args);
        if (cmd == "encode") cmd_encode(a);
        else if (cmd == "anim") cmd_anim(a);
        else if (cmd == "decode") cmd_decode(a, false);
        else if (cmd == "region") cmd_decode(a, true);
        else if (cmd == "preview") cmd_preview(a);
        else if (cmd == "info") cmd_info(a);
        else if (cmd == "bench") cmd_bench(a);
        else throw std::invalid_argument("Unknown command " + cmd + " (see --help)");
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
