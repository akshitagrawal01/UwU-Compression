#pragma once
// The files inside UwU-Setup.exe: one compressed block, using the compressor built into Windows (LZMS).
// Uncompressed layout: u32 count, then per file: u16 name length, name (ASCII), u32 size, u32 CRC, bytes.
// The resource itself starts with "UWUP" and the uncompressed size (u32).
#include <windows.h>
#include <compressapi.h>

#include "uwu_core.hpp"

namespace uwu {

struct PayloadFile { std::wstring name; Bytes data; };

inline uint32_t payload_crc(const uint8_t* p, size_t n) {
    uint32_t c = ~0u;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return ~c;
}

struct Lzms {
    HMODULE m = LoadLibraryExW(L"cabinet.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    template <typename Fn> Fn get(const char* name, Fn) const {
        Fn f = nullptr;
        load_sym(m, name, f);
        return f;
    }
};

inline bool payload_pack(const std::vector<PayloadFile>& files, Bytes& out) {
    Bytes raw;
    auto put = [&](uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) raw.push_back(uint8_t(v >> (8 * i))); };
    put(uint32_t(files.size()), 4);
    for (auto& f : files) {
        const std::string n = to_utf8(f.name);
        put(uint32_t(n.size()), 2);
        raw.insert(raw.end(), n.begin(), n.end());
        put(uint32_t(f.data.size()), 4);
        put(payload_crc(f.data.data(), f.data.size()), 4);
        raw.insert(raw.end(), f.data.begin(), f.data.end());
    }
    Lzms z;
    auto create = z.get("CreateCompressor", &CreateCompressor);
    auto run = z.get("Compress", &Compress);
    COMPRESSOR_HANDLE h = nullptr;
    if (!create || !run || !create(COMPRESS_ALGORITHM_LZMS, nullptr, &h)) return false;
    out.assign(raw.size() + 65536, 0);
    std::memcpy(out.data(), "UWUP", 4);
    for (int i = 0; i < 4; ++i) out[size_t(4 + i)] = uint8_t(raw.size() >> (8 * i));
    SIZE_T n = 0;
    if (!run(h, raw.data(), raw.size(), out.data() + 8, out.size() - 8, &n)) return false;
    out.resize(n + 8);
    return true;
}

inline bool payload_unpack(const uint8_t* p, size_t len, std::vector<PayloadFile>& files) {
    if (len < 12 || std::memcmp(p, "UWUP", 4)) return false;
    const size_t size = le32(p + 4);
    if (size > (256u << 20)) return false;
    Bytes raw(size);
    Lzms z;
    auto create = z.get("CreateDecompressor", &CreateDecompressor);
    auto run = z.get("Decompress", &Decompress);
    DECOMPRESSOR_HANDLE h = nullptr;
    SIZE_T n = 0;
    if (!create || !run || !create(COMPRESS_ALGORITHM_LZMS, nullptr, &h) || !run(h, const_cast<uint8_t*>(p + 8), len - 8, raw.data(), size, &n) || n != size || n < 4) return false;
    size_t at = 4;
    for (uint32_t k = le32(raw.data()); k; --k) {
        if (size - at < 2) return false;
        const size_t nl = raw[at] | size_t(raw[at + 1]) << 8;
        at += 2;
        if (size - at < nl + 8) return false;
        PayloadFile f;
        f.name = to_wide(std::string(raw.begin() + long(at), raw.begin() + long(at + nl)));
        at += nl;
        const uint32_t bytes = le32(&raw[at]), crc = le32(&raw[at + 4]);
        at += 8;
        if (size - at < bytes || payload_crc(raw.data() + at, bytes) != crc) return false;
        f.data.assign(raw.begin() + long(at), raw.begin() + long(at + bytes));
        at += bytes;
        files.push_back(std::move(f));
    }
    return !files.empty();
}

} // namespace uwu
