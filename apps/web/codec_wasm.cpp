// WebAssembly entry points. The decoder module has everything except wasm_encode, which is in the encoder
// module (-DCODEC_WASM_ENCODER). The JavaScript side is npm/index.js and npm/encode.js.
#include "../../cpp/uwu_any.h"

#include <cstdlib>
#include <emscripten/emscripten.h>
#define WASM_EXPORT extern "C" EMSCRIPTEN_KEEPALIVE

WASM_EXPORT void* wasm_alloc(size_t size) { return std::malloc(size ? size : 1); }
WASM_EXPORT void wasm_free(void* ptr) { codec_free(ptr); }
WASM_EXPORT const char* wasm_last_error() { return codec_last_error(); }

#if !defined(CODEC_WASM_ENCODER)

namespace {

constexpr uint32_t kFlags = UWU_DECODE_8BIT | UWU_DECODE_RGBA;

uint32_t limits(uint32_t& max_pixels, int trusted) {
    if (trusted) return kFlags;
    if (!max_pixels) max_pixels = 64000000;
    return kFlags | UWU_DECODE_UNTRUSTED;
}

// Same order as FIELDS in npm/index.js.
void put(const uwu_image& img, uint32_t* out) {
    out[0] = uint32_t(img.width);
    out[1] = uint32_t(img.height);
    out[2] = uint32_t(uintptr_t(img.pixels));
    out[3] = uint32_t(img.size);
    out[4] = img.flags;
    out[5] = uint32_t(img.frame_count);
    out[6] = uint32_t(img.loop_count);
    out[7] = uint32_t(img.duration_ms);
}

uwu_image blank() {
    uwu_image img{};
    img.struct_size = sizeof(img);
    return img;
}

} // namespace

// First frame as RGBA, or the JPEG file when flags has UWU_PIXELS_ARE_JPEG.
WASM_EXPORT int wasm_decode(const uint8_t* file, size_t len, uint32_t max_pixels, int trusted, uint32_t* out) {
    uwu_image img = blank();
    const uint32_t flags = limits(max_pixels, trusted) | UWU_DECODE_JPEG_BYTES;
    if (uwu_decode_any_c(file, len, 0, max_pixels, flags, &img) != 0) return -1;
    put(img, out);
    return 0;
}

// Number of parts for wasm_decode_part, 1 = use wasm_decode, -1 = error. out: the whole picture, without pixels.
WASM_EXPORT int wasm_parts(const uint8_t* file, size_t len, uint32_t max_pixels, int trusted, uint32_t* out) {
    uwu_image img = blank();
    int parts = 1;
    const uint32_t flags = limits(max_pixels, trusted);
    if (uwu_part_count_c(file, len, max_pixels, flags, &parts, &img) != 0) return -1;
    put(img, out);
    return parts;
}

// Returns the first row of the part in the picture, -1 = error. out: the rows of the part.
WASM_EXPORT int wasm_decode_part(const uint8_t* file, size_t len, int part, uint32_t* out) {
    uwu_image img = blank();
    int y = 0;
    if (uwu_decode_part_c(file, len, part, kFlags, &y, &img) != 0) return -1;
    put(img, out);
    return y;
}

WASM_EXPORT void* wasm_anim_open(const uint8_t* file, size_t len, uint32_t max_pixels, int trusted) {
    uwu_image img = blank();
    void* handle = nullptr;
    const uint32_t flags = limits(max_pixels, trusted);
    return uwu_anim_open_c(file, len, max_pixels, flags, &handle, &img) == 0 ? handle : nullptr;
}

// 0 = next frame in out, 1 = no more frames, -1 = error.
WASM_EXPORT int wasm_anim_next(void* handle, uint32_t* out) {
    uwu_image img = blank();
    const int rc = uwu_anim_next_c(handle, &img);
    if (rc == 0) put(img, out);
    return rc;
}

WASM_EXPORT void wasm_anim_close(void* handle) { uwu_anim_close_c(handle); }

// name: "iccp", "exif" or "xmp ". out: pointer (0 if the file has none), byte length.
WASM_EXPORT int wasm_chunk(const uint8_t* file, size_t len, const char* name, uint32_t* out) {
    uint8_t* data = nullptr;
    size_t size = 0;
    if (uwu_get_chunk_c(file, len, name, &data, &size) != 0) return -1;
    out[0] = uint32_t(uintptr_t(data));
    out[1] = uint32_t(size);
    return 0;
}

#else

// RGBA pixels to a file; the alpha channel is stored only when it is needed.
// preset: UWU_PRESET_*. out: pointer, byte length.
WASM_EXPORT int wasm_encode(uint8_t* rgba, int width, int height, int lossless, double q, int preset, uint32_t* out) {
    const size_t n = size_t(width) * size_t(height);
    bool opaque = true;
    for (size_t i = 0; i < n && opaque; ++i) opaque = rgba[i * 4 + 3] == 255;
    if (opaque) {
        for (size_t i = 1; i < n; ++i) {
            for (int c = 0; c < 3; ++c) rgba[i * 3 + c] = rgba[i * 4 + c];
        }
    }
    uwu_encode_params p{};
    p.struct_size = sizeof(p);
    p.width = width;
    p.height = height;
    p.channels = opaque ? 3 : 4;
    p.lossless = lossless;
    p.q = q;
    p.preset = preset;
    p.threads = 1;
    uint8_t* data = nullptr;
    size_t size = 0;
    if (uwu_encode_c(&p, rgba, &data, &size) != 0) return -1;
    out[0] = uint32_t(uintptr_t(data));
    out[1] = uint32_t(size);
    return 0;
}
#endif
