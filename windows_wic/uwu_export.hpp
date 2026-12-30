#pragma once
// Turns a .uwu file back into PNG or JPG, with its metadata. Used by the converter and by "Save as" in the viewer.
#include "uwu_core.hpp"

namespace uwu {

enum class Target { Auto, Png, Jpg };  // Auto: the original JPEG when the file holds one, otherwise PNG

inline uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0) {
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t v = i;
            for (int k = 0; k < 8; ++k) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            t[i] = v;
        }
        return t;
    }();
    c = ~c;
    while (n--) c = table[(c ^ *p++) & 255] ^ (c >> 8);
    return ~c;
}

inline HRESULT wic_encode(const uint8_t* px, int w, int h, size_t stride, WICPixelFormatGUID pf, bool jpg, double dpiX, double dpiY, Bytes& out) {
    ComPtr<IWICImagingFactory> fac;
    ComPtr<IStream> st;
    ComPtr<IWICBitmapEncoder> enc;
    ComPtr<IWICBitmapFrameEncode> fr;
    ComPtr<IPropertyBag2> bag;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(fac.put()));
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, st.put());
    if (SUCCEEDED(hr)) hr = fac->CreateEncoder(jpg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, enc.put());
    if (SUCCEEDED(hr)) hr = enc->Initialize(st.get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(fr.put(), bag.put());
    if (SUCCEEDED(hr) && jpg) {
        wchar_t q[] = L"ImageQuality", sub[] = L"JpegYCrCbSubsampling";
        PROPBAG2 o[2]{};
        VARIANT v[2]{};
        o[0].pstrName = q;
        v[0].vt = VT_R4;
        v[0].fltVal = 0.92f;
        o[1].pstrName = sub;
        v[1].vt = VT_UI1;
        v[1].bVal = WICJpegYCrCbSubsampling444;
        hr = bag->Write(2, o, v);
    }
    if (SUCCEEDED(hr)) hr = fr->Initialize(bag.get());
    if (SUCCEEDED(hr)) hr = fr->SetSize(UINT(w), UINT(h));
    if (SUCCEEDED(hr)) hr = fr->SetResolution(dpiX, dpiY);
    const WICPixelFormatGUID want = pf;
    if (SUCCEEDED(hr)) hr = fr->SetPixelFormat(&pf);
    if (SUCCEEDED(hr) && !IsEqualGUID(pf, want)) hr = WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    for (int y = 0; SUCCEEDED(hr) && y < h; y += 64) {  // in strips: a single call is limited to 4 GB
        const int rows = std::min(64, h - y);
        hr = fr->WritePixels(UINT(rows), UINT(stride), UINT(stride * size_t(rows)), const_cast<uint8_t*>(px + size_t(y) * stride));
    }
    if (SUCCEEDED(hr)) hr = fr->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (FAILED(hr)) return hr;
    HGLOBAL g = nullptr;
    STATSTG s{};
    if (FAILED(hr = GetHGlobalFromStream(st.get(), &g)) || FAILED(hr = st->Stat(&s, STATFLAG_NONAME))) return hr;
    const uint8_t* p = static_cast<const uint8_t*>(GlobalLock(g));
    if (!p) return E_FAIL;
    out.assign(p, p + size_t(s.cbSize.QuadPart));
    GlobalUnlock(g);
    return S_OK;
}

inline void put_be32(Bytes& b, uint32_t v) { for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s)); }

inline void png_add_meta(Bytes& png, const Meta& m) {
    if (png.size() < 33) return;
    Bytes add;
    auto chunk = [&](const char* name, const Bytes& d) {
        put_be32(add, uint32_t(d.size()));
        const size_t at = add.size();
        add.insert(add.end(), name, name + 4);
        add.insert(add.end(), d.begin(), d.end());
        put_be32(add, crc32(add.data() + at, add.size() - at));
    };
    if (m.cicp.size() == 4) chunk("cICP", m.cicp);
    if (!m.icc.empty()) {
        Bytes d{'I', 'C', 'C', 0, 0, 0x78, 0x01};  // name, method, then zlib with stored blocks
        uint32_t a = 1, b = 0;
        for (size_t i = 0; i < m.icc.size();) {
            const size_t n = std::min<size_t>(65535, m.icc.size() - i);
            d.insert(d.end(), {uint8_t(i + n == m.icc.size()), uint8_t(n), uint8_t(n >> 8), uint8_t(~n), uint8_t(~n >> 8)});
            d.insert(d.end(), m.icc.begin() + ptrdiff_t(i), m.icc.begin() + ptrdiff_t(i + n));
            i += n;
        }
        for (uint8_t c : m.icc) { a = (a + c) % 65521; b = (b + a) % 65521; }
        put_be32(d, b << 16 | a);
        chunk("iCCP", d);
    }
    if (!m.exif.empty()) chunk("eXIf", m.exif);
    if (!m.xmp.empty()) {
        static const char k[] = "XML:com.adobe.xmp\0\0\0\0";  // keyword, not compressed, no language
        Bytes d(k, k + sizeof(k));
        d.insert(d.end(), m.xmp.begin(), m.xmp.end());
        chunk("iTXt", d);
    }
    if (add.empty()) return;
    // WIC writes sRGB/gAMA chunks; a file must not have both sRGB and iCCP.
    if (!m.icc.empty())
        for (size_t i = 33; i + 12 <= png.size();) {
            const size_t n = size_t(be32(&png[i])) + 12;
            if (n > png.size() - i || !std::memcmp(&png[i + 4], "IDAT", 4)) break;
            if (!std::memcmp(&png[i + 4], "sRGB", 4) || !std::memcmp(&png[i + 4], "gAMA", 4) || !std::memcmp(&png[i + 4], "cHRM", 4))
                png.erase(png.begin() + ptrdiff_t(i), png.begin() + ptrdiff_t(i + n));
            else i += n;
        }
    png.insert(png.begin() + 33, add.begin(), add.end());
}

// Returns false when a block is too long for a JPEG segment and had to be left out.
inline bool jpg_add_meta(Bytes& jpg, const Meta& m) {
    if (jpg.size() < 4) return false;
    bool all = true;
    Bytes add;
    auto seg = [&](uint8_t marker, const char* id, size_t idLen, const uint8_t* p, size_t n) {
        const size_t L = 2 + idLen + n;
        if (L > 65535) { all = false; return; }
        add.insert(add.end(), {0xFF, marker, uint8_t(L >> 8), uint8_t(L)});
        add.insert(add.end(), id, id + idLen);
        add.insert(add.end(), p, p + n);
    };
    if (!m.exif.empty()) seg(0xE1, "Exif\0", 6, m.exif.data(), m.exif.size());
    if (!m.xmp.empty()) seg(0xE1, "http://ns.adobe.com/xap/1.0/", 29, m.xmp.data(), m.xmp.size());
    const size_t part = 65519, cnt = (m.icc.size() + part - 1) / part;
    if (cnt > 255) all = false;
    else for (size_t i = 0; i < cnt; ++i) {
        std::string id("ICC_PROFILE\0", 12);
        id.push_back(char(i + 1));
        id.push_back(char(cnt));
        seg(0xE2, id.data(), 14, m.icc.data() + i * part, std::min(part, m.icc.size() - i * part));
    }
    size_t at = 2;
    if (jpg[2] == 0xFF && jpg[3] == 0xE0 && jpg.size() > 6) at += 2 + (size_t(jpg[4]) << 8 | jpg[5]);  // after JFIF
    if (at > jpg.size()) return false;
    jpg.insert(jpg.begin() + ptrdiff_t(at), add.begin(), add.end());
    return all;
}

// 9..16-bit images: PNG can hold them, so they must not be cut to 8 bits.
inline HRESULT export_deep_png(const Api& a, const uint8_t* blob, size_t len, Bytes& out, std::wstring& err) {
    uwu_image o{};
    o.struct_size = sizeof(o);
    uwu_image i = o;
    if (a.info(blob, len, &i) != 0) return fail(&err, WINCODEC_ERR_BADIMAGE, a.error());
    const bool al = i.flags & UWU_HAS_ALPHA;
    if (a.decode(blob, len, 0, kMaxPixels, al ? UWU_DECODE_RGBA : UWU_DECODE_RGB, &o) != 0) return fail(&err, WINCODEC_ERR_BADIMAGE, a.error());
    std::shared_ptr<uint8_t> hold(o.pixels, a.free);
    if (o.bit_depth <= 8 || o.bit_depth > 16) return fail(&err, WINCODEC_ERR_BADIMAGE, L"Unexpected bit depth.");
    auto* s = reinterpret_cast<uint16_t*>(o.pixels);
    const uint32_t top = (1u << o.bit_depth) - 1;
    for (uint64_t k = 0, n = o.size / 2; k < n; ++k) s[k] = uint16_t((uint32_t(s[k]) * 65535u + top / 2) / top);
    return wic_encode(o.pixels, o.width, o.height, size_t(o.stride), al ? GUID_WICPixelFormat64bppRGBA : GUID_WICPixelFormat48bppRGB, false, 96, 96, out);
}

// `isJpg` tells the caller which extension the result needs. `note` lists anything that could not be kept.
inline HRESULT export_image(const Api& a, const Bytes& blob, Target want, Bytes& out, bool& isJpg, std::wstring& note, std::wstring& err) {
    Picture p;
    DecodeOptions opt;
    opt.pixels = want == Target::Png;
    HRESULT hr = decode(a, blob.data(), blob.size(), opt, p, &err);
    if (FAILED(hr)) return hr;
    if (p.payload == UWU_PAYLOAD_JPEG && want != Target::Png) {
        out = std::move(p.jpeg);
        isJpg = true;
        note = L"Original JPEG restored, byte for byte";
        return S_OK;
    }
    isJpg = want == Target::Jpg;
    auto say = [&](const wchar_t* s) { note += (note.empty() ? L"" : L"; ") + std::wstring(s); };
    if (p.frames > 1) say(L"only the first picture of the animation was saved");
    if (isJpg) {
        if (p.bits > 8) say(L"reduced to 8 bits");
        if (p.ch == 4) {
            say(L"JPG has no transparency: white background");
            uint8_t* d = p.px.get();
            for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i)
                for (int k = 0; k < 3; ++k) d[i * 3 + k] = uint8_t((d[i * 4 + k] * d[i * 4 + 3] + 255 * (255 - d[i * 4 + 3]) + 127) / 255);
            p.ch = 3;
        }
    } else if (p.bits > 8) {
        if (FAILED(hr = export_deep_png(a, blob.data(), blob.size(), out, err))) return hr;
        if (!icc_is_rgb(p.meta.icc)) p.meta.icc.clear();
        png_add_meta(out, p.meta);
        return S_OK;
    } else if (p.orientation != 1) {  // most programs ignore the orientation tag in a PNG
        if (!make_upright(p)) return fail(&err, E_OUTOFMEMORY, L"Not enough memory.");
        exif_set_upright(p.meta.exif);
        say(L"turned upright");
    }
    if (!p.meta.icc.empty() && !icc_is_rgb(p.meta.icc)) {  // grey or CMYK profile, but the pixels are RGB now
        p.meta.icc.clear();
        say(L"grey or CMYK colour profile not kept");
    }
    hr = wic_encode(p.px.get(), p.w, p.h, p.stride(), p.ch == 4 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR, isJpg, p.dpiX, p.dpiY, out);
    if (FAILED(hr)) return fail(&err, hr, L"Windows could not write the image (" + win_error(DWORD(hr)) + L").");
    if (!isJpg) png_add_meta(out, p.meta);
    else if (!jpg_add_meta(out, p.meta)) say(L"some photo information was too long for JPG");
    return S_OK;
}

} // namespace uwu
