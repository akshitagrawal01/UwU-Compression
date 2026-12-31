/* C interface of codec_native: read and write every kind of .uwu file. See docs/BITSTREAM_SPEC.md.
 * Plain C, no dependencies. Programs that load the library at run time can use the *_fn types. */
#ifndef UWU_ANY_H
#define UWU_ANY_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* uwu_image.payload */
enum {
    UWU_PAYLOAD_UNKNOWN = 0,
    UWU_PAYLOAD_V6 = 1,    /* lossy */
    UWU_PAYLOAD_LL = 2,    /* lossless, 8 bits */
    UWU_PAYLOAD_HBD = 3,   /* lossless, 8 to 16 bits */
    UWU_PAYLOAD_JPEG = 4   /* packed JPEG file */
};

/* uwu_image.flags */
enum {
    UWU_HAS_ALPHA = 1,
    UWU_HAS_ICC = 2,         /* read it with uwu_get_chunk_c(.., "iccp", ..) */
    UWU_HAS_EXIF = 4,
    UWU_HAS_XMP = 8,
    UWU_HAS_CICP = 16,       /* uwu_image.cicp is set */
    UWU_HAS_PREVIEW = 32,    /* uwu_decode_preview_c works */
    UWU_IS_TILED = 64,       /* region decode reads only the tiles it needs */
    UWU_IS_ANIMATED = 128,
    UWU_PIXELS_ARE_JPEG = 256 /* pixels holds the original .jpg file, not pixels */
};

/* decode_flags argument */
enum {
    UWU_DECODE_8BIT = 1,       /* scale 9..16 bit samples to 8 bits */
    UWU_DECODE_RGBA = 2,       /* always 4 channels; alpha 255 (or the maximum) when there is none */
    UWU_DECODE_RGB = 4,        /* always 3 channels; alpha is dropped */
    UWU_DECODE_BGR = 8,        /* B,G,R(,A) order instead of R,G,B(,A) */
    UWU_DECODE_JPEG_BYTES = 16,/* packed JPEG: return the original .jpg file instead of pixels */
    UWU_DECODE_UNTRUSTED = 32  /* also refuse tiny files that claim a huge size (see section 6 of the spec) */
};

typedef struct uwu_image {
    uint32_t struct_size;    /* set to sizeof(uwu_image) before the call */
    int32_t width, height;   /* of the returned pixels */
    int32_t channels;        /* 1 gray, 2 gray+alpha, 3 RGB, 4 RGBA */
    int32_t bit_depth;       /* 8: uint8 samples. 9..16: uint16 samples, 0 .. 2^bit_depth - 1 */
    int32_t frame_count;     /* 1 for still images */
    int32_t loop_count;      /* 0 = forever */
    int32_t frame_index;
    int32_t duration_ms;     /* of this frame */
    int32_t payload;         /* UWU_PAYLOAD_* */
    uint32_t flags;          /* UWU_HAS_* and so on */
    int32_t orientation;     /* EXIF orientation 1..8, 1 = normal. It is NOT applied to the pixels */
    int32_t tile_width, tile_height; /* 0 when not tiled */
    int32_t full_width, full_height; /* of the whole image: differs from width/height for previews and regions */
    uint8_t cicp[4];         /* primaries, transfer, matrix, full range (H.273) */
    uint32_t reserved;       /* 0 */
    uint64_t stride;         /* bytes per row; rows are tightly packed */
    uint64_t size;           /* bytes in pixels */
    uint8_t* pixels;         /* free with codec_free */
} uwu_image;

/* All functions return 0 = OK, -1 = error; then codec_last_error() has the text and codec_last_error_code() one of: */
enum {
    UWU_ERR_INVALID_ARG = -1,
    UWU_ERR_CORRUPT = -2,   /* damaged, unsupported or over max_pixels */
    UWU_ERR_OOM = -3,
    UWU_ERR_INTERNAL = -4,
    UWU_ERR_NEED_MORE = -5  /* preview of a partial file: more bytes are needed */
};

/* max_pixels in the calls below: refuse larger images before memory is allocated; 0 = the library limit (134217728). */

enum { UWU_PRESET_DEFAULT = 0, UWU_PRESET_FAST = 1, UWU_PRESET_REALTIME = 2 /* lossy only */ };

typedef struct uwu_encode_params {
    uint32_t struct_size;    /* set to sizeof(uwu_encode_params); set every field you do not use to 0 */
    int32_t width, height;
    int32_t channels;        /* 1 gray, 2 gray+alpha, 3 RGB, 4 RGBA */
    int32_t bit_depth;       /* 0 or 8: uint8 samples. 9..16: uint16 samples (lossless only) */
    int32_t lossless;        /* 0 = lossy, 1 = lossless. Alpha is always stored exactly */
    double q;                /* lossy quantizer: smaller = better quality and larger file. 0 = 12 */
    int32_t preset;          /* UWU_PRESET_* */
    int32_t tune;            /* lossy: 0 = visual quality, 1 = lowest pixel error (PSNR) */
    int32_t threads;         /* 0 = automatic; never changes the output */
    int32_t tile_size;       /* 0 = one piece; else tiles of this size (multiple of 64) for fast region decode.
                              * Lossy: use 512 or more and q up to about 20, or borders may show in smooth areas */
    int32_t preview;         /* 0 = none; else longest side of a small preview stored first in the file (16..1024) */
    int32_t verify;          /* 1 = decode the result again and fail if it is not what the encoder meant */
    int32_t frame_count;     /* 0 or 1 = still image; else pixels holds this many full frames in a row */
    int32_t loop_count;      /* 0 = forever */
    int32_t has_cicp;        /* 1 = store cicp */
    uint8_t cicp[4];         /* primaries, transfer (16 PQ, 18 HLG), matrix, full range */
    uint32_t reserved;
    const int32_t* durations_ms; /* frame_count entries, NULL = 100 ms each */
    const uint8_t* icc;  uint64_t icc_size;    /* metadata, NULL = none */
    const uint8_t* exif; uint64_t exif_size;   /* starts with "II" or "MM" */
    const uint8_t* xmp;  uint64_t xmp_size;
    const uint8_t* mdcv; /* 24 bytes, NULL = none: mastering display colour volume, see the spec */
    const uint8_t* clli; /* 8 bytes, NULL = none: content light level */
    const char* advanced; /* NULL, or "name=value,name=value" for codec developers; see codec_any.cpp */
} uwu_encode_params;

/* Images. Buffers returned through uint8_t** and uwu_image.pixels are freed with codec_free. */
typedef int (*uwu_encode_fn)(const uwu_encode_params* params, const void* pixels, uint8_t** out, size_t* out_len);
typedef int (*uwu_info_any_fn)(const uint8_t* blob, size_t len, uwu_image* out);
typedef int (*uwu_decode_any_fn)(const uint8_t* blob, size_t len, int frame, uint64_t max_pixels,
                                 uint32_t decode_flags, uwu_image* out);
typedef int (*uwu_decode_region_fn)(const uint8_t* blob, size_t len, int x, int y, int w, int h,
                                    uint64_t max_pixels, uint32_t decode_flags, uwu_image* out);
typedef int (*uwu_decode_preview_fn)(const uint8_t* blob, size_t len, uint32_t decode_flags, uwu_image* out);
typedef int (*uwu_anim_open_fn)(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t decode_flags,
                                void** out_handle, uwu_image* out_info);
typedef int (*uwu_anim_next_fn)(void* handle, uwu_image* out);
typedef void (*uwu_anim_close_fn)(void* handle);

/* JPEG files: smaller, and the exact original file comes back. */
typedef int (*uwu_pack_jpeg_fn)(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len);
typedef int (*uwu_unpack_jpeg_fn)(const uint8_t* blob, size_t len, uint8_t** out_jpg, size_t* out_len);

/* Metadata. name is 4 characters: "iccp", "exif", "xmp ", "cicp", "mdcv", "clli". *out is NULL when there is none. */
typedef int (*uwu_get_chunk_fn)(const uint8_t* blob, size_t len, const char* name, uint8_t** out, size_t* out_len);
/* Takes ICC, EXIF and XMP out of a JPEG file as a list of chunks: 4 characters, u32 LE size, data. */
typedef int (*uwu_jpeg_metadata_fn)(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len);

typedef const char* (*codec_version_fn)(void);
typedef const char* (*codec_last_error_fn)(void);
typedef int (*codec_last_error_code_fn)(void);
typedef void (*codec_free_fn)(void* p);

#ifndef UWU_API
#define UWU_API
#endif
UWU_API int uwu_encode_c(const uwu_encode_params* params, const void* pixels, uint8_t** out, size_t* out_len);
UWU_API int uwu_info_any_c(const uint8_t* blob, size_t len, uwu_image* out);
UWU_API int uwu_decode_any_c(const uint8_t* blob, size_t len, int frame, uint64_t max_pixels,
                             uint32_t decode_flags, uwu_image* out);
UWU_API int uwu_decode_region_c(const uint8_t* blob, size_t len, int x, int y, int w, int h,
                                uint64_t max_pixels, uint32_t decode_flags, uwu_image* out);
// For programs with their own workers: the number of parts of a picture that can be decoded apart from each other.
// 1 = use uwu_decode_any_c. Checks the whole file and fills *out like uwu_info_any_c.
UWU_API int uwu_part_count_c(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t decode_flags,
                             int* out_parts, uwu_image* out);
// Part 0 to parts - 1 of a file that uwu_part_count_c has accepted: full rows, the first one is row *out_y.
UWU_API int uwu_decode_part_c(const uint8_t* blob, size_t len, int part, uint32_t decode_flags, int* out_y,
                              uwu_image* out);
UWU_API int uwu_decode_preview_c(const uint8_t* blob, size_t len, uint32_t decode_flags, uwu_image* out);
UWU_API int uwu_anim_open_c(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t decode_flags,
                            void** out_handle, uwu_image* out_info);
UWU_API int uwu_anim_next_c(void* handle, uwu_image* out);
UWU_API void uwu_anim_close_c(void* handle);
UWU_API int uwu_pack_jpeg_c(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len);
UWU_API int uwu_unpack_jpeg_c(const uint8_t* blob, size_t len, uint8_t** out_jpg, size_t* out_len);
UWU_API int uwu_get_chunk_c(const uint8_t* blob, size_t len, const char* name, uint8_t** out, size_t* out_len);
UWU_API int uwu_jpeg_metadata_c(const uint8_t* jpg, size_t len, uint8_t** out, size_t* out_len);
UWU_API const char* codec_version(void);
UWU_API const char* codec_last_error(void);
UWU_API int codec_last_error_code(void);
UWU_API void codec_free(void* p);

#ifdef __cplusplus
}
#endif
#endif
