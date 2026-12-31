// C interface: see uwu_any.h.
#include <cstdint>
#if defined(_WIN32)
#define UWU_API __declspec(dllexport)
#else
#define UWU_API __attribute__((visibility("default")))
#endif
#include "uwu_any.h"
#include "uwu_version.h"

#include "codec_any.hpp"
#include "codec_box.hpp"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>

static constexpr const char* CODEC_VERSION_STR = UWU_VERSION;

static_assert(sizeof(uwu_image) == 88 + sizeof(uint64_t), "uwu_image layout is part of the interface");

static thread_local std::string g_err;
static thread_local int g_err_code = 0;

static int set_error(int code, const char* msg) {
    g_err_code = code;
    try { g_err = msg; } catch (...) { g_err.clear(); }
    return -1;
}

// Runs fn and turns exceptions into an error code. fn returns the value for the caller.
template <typename F>
static int guarded(F&& fn) {
    g_err.clear();
    g_err_code = 0;
    try {
        return fn();
    } catch (const codec_box::NeedMore& e) {
        return set_error(UWU_ERR_NEED_MORE, e.what());
    } catch (const std::invalid_argument& e) {
        return set_error(UWU_ERR_INVALID_ARG, e.what());
    } catch (const std::bad_alloc&) {
        return set_error(UWU_ERR_OOM, "Out of memory");
    } catch (const std::length_error&) {
        return set_error(UWU_ERR_OOM, "Out of memory");
    } catch (const std::runtime_error& e) {
        return set_error(UWU_ERR_CORRUPT, e.what());
    } catch (const std::exception& e) {
        return set_error(UWU_ERR_INTERNAL, e.what());
    } catch (...) {
        return set_error(UWU_ERR_INTERNAL, "Unknown error");
    }
}

static void need(bool ok) {
    if (!ok) throw std::invalid_argument("A required argument is missing");
}

static int give(const std::vector<uint8_t>& v, uint8_t** out, size_t* out_len) {
    uint8_t* p = static_cast<uint8_t*>(std::malloc(v.size() ? v.size() : 1));
    if (!p) throw std::bad_alloc();
    if (!v.empty()) std::memcpy(p, v.data(), v.size());
    *out = p;
    *out_len = v.size();
    return 0;
}

static void reset(uint8_t** out, size_t* out_len) {
    need(out && out_len);
    *out = nullptr;
    *out_len = 0;
}

extern "C" {

UWU_API const char* codec_version(void) { return CODEC_VERSION_STR; }
UWU_API int codec_last_error_code(void) { return g_err_code; }
UWU_API const char* codec_last_error(void) { return g_err.c_str(); }
UWU_API void codec_free(void* p) { std::free(p); }

UWU_API int uwu_encode_c(const uwu_encode_params* params, const void* pixels, uint8_t** out, size_t* out_len) {
    return guarded([&] {
        reset(out, out_len);
        need(params && pixels);
        return give(codec_any::encode(*params, pixels), out, out_len);
    });
}

UWU_API int uwu_info_any_c(const uint8_t* blob, size_t len, uwu_image* out) {
    return guarded([&] {
        need(blob && out);
        codec_any::info(blob, len, *out);
        return 0;
    });
}

UWU_API int uwu_decode_any_c(const uint8_t* blob, size_t len, int frame, uint64_t max_pixels,
                             uint32_t decode_flags, uwu_image* out) {
    return guarded([&] {
        need(blob && out);
        codec_any::decode(blob, len, frame, max_pixels, decode_flags, *out);
        return 0;
    });
}

UWU_API int uwu_decode_region_c(const uint8_t* blob, size_t len, int x, int y, int w, int h,
                                uint64_t max_pixels, uint32_t decode_flags, uwu_image* out) {
    return guarded([&] {
        need(blob && out);
        codec_any::decode_region(blob, len, x, y, w, h, max_pixels, decode_flags, *out);
        return 0;
    });
}

UWU_API int uwu_part_count_c(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t decode_flags,
                             int* out_parts, uwu_image* out) {
    return guarded([&] {
        need(blob && out && out_parts);
        *out_parts = codec_any::parts(blob, len, max_pixels, decode_flags, *out);
        return 0;
    });
}

UWU_API int uwu_decode_part_c(const uint8_t* blob, size_t len, int part, uint32_t decode_flags, int* out_y,
                              uwu_image* out) {
    return guarded([&] {
        need(blob && out && out_y);
        codec_any::decode_part(blob, len, part, decode_flags, *out, *out_y);
        return 0;
    });
}

UWU_API int uwu_decode_preview_c(const uint8_t* blob, size_t len, uint32_t decode_flags, uwu_image* out) {
    return guarded([&] {
        need(blob && out);
        codec_any::decode_preview(blob, len, decode_flags, *out);
        return 0;
    });
}

UWU_API int uwu_anim_open_c(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t decode_flags,
                            void** out_handle, uwu_image* out_info) {
    return guarded([&] {
        need(out_handle);
        *out_handle = nullptr;
        need(blob);
        auto p = std::make_unique<codec_any::Player>(blob, len, max_pixels, decode_flags);
        if (out_info) p->info(*out_info);
        *out_handle = p.release();
        return 0;
    });
}

UWU_API int uwu_anim_next_c(void* handle, uwu_image* out) {
    return guarded([&] {
        need(handle && out);
        return static_cast<codec_any::Player*>(handle)->next(*out) ? 0 : 1;
    });
}

UWU_API void uwu_anim_close_c(void* handle) { delete static_cast<codec_any::Player*>(handle); }

UWU_API int uwu_pack_jpeg_c(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len) {
    return guarded([&] {
        reset(out, out_len);
        need(jpg);
        return give(codec_any::pack_jpeg(jpg, len), out, out_len);
    });
}

UWU_API int uwu_unpack_jpeg_c(const uint8_t* blob, size_t len, uint8_t** out_jpg, size_t* out_len) {
    return guarded([&] {
        reset(out_jpg, out_len);
        need(blob);
        return give(codec_any::unpack_jpeg(blob, len), out_jpg, out_len);
    });
}

UWU_API int uwu_get_chunk_c(const uint8_t* blob, size_t len, const char* name, uint8_t** out, size_t* out_len) {
    return guarded([&] {
        reset(out, out_len);
        need(blob && name && std::strlen(name) == 4);
        const auto f = codec_box::parse(blob, len, false);
        const auto* c = f.find(name);
        if (c) codec_box::verify_chunk(blob, *c);
        return c ? give({c->v.data, c->v.data + c->v.size}, out, out_len) : 0;
    });
}

UWU_API int uwu_jpeg_metadata_c(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len) {
    return guarded([&] {
        reset(out, out_len);
        need(jpg);
        const auto j = codec_box::read_jpeg(jpg, len);
        std::vector<uint8_t> list; // name[4], u32 size, data
        const auto add = [&](const char* name, const std::vector<uint8_t>& data) {
            if (data.empty()) return;
            list.insert(list.end(), name, name + 4);
            codec_box::put_u32(list, uint32_t(data.size()));
            list.insert(list.end(), data.begin(), data.end());
        };
        add("iccp", j.icc);
        add("exif", j.exif);
        add("xmp ", j.xmp);
        return give(list, out, out_len);
    });
}

} // extern "C"
