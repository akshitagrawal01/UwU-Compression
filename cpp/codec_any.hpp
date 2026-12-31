#pragma once
// Reads and writes complete .uwu files: still images, tile grids, animations, packed JPEG files,
// previews and metadata. The structs are the ones of the C interface (uwu_any.h).
// Everything here throws std::exception types; codec_capi.cpp turns them into error codes.
#include "codec_box.hpp"
#include "uwu_any.h"

#include <memory>
#include <vector>

namespace codec_any {

std::vector<uint8_t> encode(const uwu_encode_params& params, const void* pixels);
std::vector<uint8_t> pack_jpeg(const uint8_t* jpg, size_t len);
std::vector<uint8_t> unpack_jpeg(const uint8_t* blob, size_t len);

// The decoders fill `out` and allocate out.pixels with malloc. out.struct_size must be set.
void info(const uint8_t* blob, size_t len, uwu_image& out);
void decode(const uint8_t* blob, size_t len, int frame, uint64_t max_pixels, uint32_t flags, uwu_image& out);
// Parts of a picture that can be decoded apart from each other, for callers with their own workers. parts() checks
// the whole file; 1 = use decode(). decode_part() gives a band of full rows that starts at row y.
int parts(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t flags, uwu_image& out);
void decode_part(const uint8_t* blob, size_t len, int part, uint32_t flags, uwu_image& out, int& y);
void decode_region(const uint8_t* blob, size_t len, int x, int y, int w, int h, uint64_t max_pixels,
                   uint32_t flags, uwu_image& out);
void decode_preview(const uint8_t* blob, size_t len, uint32_t flags, uwu_image& out);

// Plays the frames in order. Still images count as one frame. Keeps its own copy of the file.
class Player {
public:
    Player(const uint8_t* blob, size_t len, uint64_t max_pixels, uint32_t flags);
    ~Player();
    void info(uwu_image& out) const;
    bool next(uwu_image& out); // false after the last frame
private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

} // namespace codec_any
