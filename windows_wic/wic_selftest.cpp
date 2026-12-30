// wic_selftest.exe <file.uwu>...: loads uwu_wic.dll without any registration and compares its pixels with
// codec_native.dll (packed JPEGs: with Windows' own JPEG decoder). Also checks part reads and thumbnails.
#include "uwu_core.hpp"

#include <thumbcache.h>

#include <cstdio>

using namespace uwu;

namespace {

constexpr CLSID kDecoder = {0xf78ff5f0, 0x05b6, 0x44d5, {0x8c, 0x3f, 0xd6, 0xa7, 0xe2, 0x4c, 0x50, 0xa7}};
constexpr CLSID kThumbs = {0x3e9a74e2, 0x8c41, 0x4f2a, {0x9d, 0x1b, 0x6a, 0x2c, 0x5e, 0x8f, 0x4b, 0x10}};
constexpr IID kIidThumbs = {0xe357fccd, 0xa995, 0x4576, {0xb0, 0x1f, 0x23, 0x46, 0x30, 0x15, 0x4e, 0x96}};
using GetClass = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);

// The longest side must be 96 and transparency must be announced.
bool thumbnail_ok(GetClass get, const Bytes& data, int w, int h, bool alpha) {
    ComPtr<IClassFactory> cf;
    ComPtr<IInitializeWithStream> init;
    ComPtr<IThumbnailProvider> tp;
    ComPtr<IStream> st;
    *st.put() = SHCreateMemStream(data.data(), UINT(data.size()));
    if (!st.get() || FAILED(get(kThumbs, IID_PPV_ARGS(cf.put()))) || FAILED(cf->CreateInstance(nullptr, IID_PPV_ARGS(init.put()))) ||
        FAILED(init->Initialize(st.get(), STGM_READ)) || FAILED(init->QueryInterface(kIidThumbs, reinterpret_cast<void**>(tp.put())))) return false;
    HBITMAP bmp = nullptr;
    WTS_ALPHATYPE at = WTSAT_UNKNOWN;
    if (FAILED(tp->GetThumbnail(96, &bmp, &at)) || !bmp) return false;
    DIBSECTION d{};
    bool ok = GetObjectW(bmp, sizeof(d), &d) == sizeof(d) && at == (alpha ? WTSAT_ARGB : WTSAT_RGB) &&
              std::max(d.dsBm.bmWidth, d.dsBm.bmHeight) == std::min(96, std::max(w, h));
    bool clear = false;
    for (LONG i = 0; ok && i < d.dsBm.bmWidth * d.dsBm.bmHeight; ++i) clear = clear || static_cast<uint8_t*>(d.dsBm.bmBits)[i * 4 + 3] != 255;
    DeleteObject(bmp);
    return ok && clear == alpha;
}

std::string test(GetClass get, const Api& a, const Bytes& data) {  // empty: passed
    uwu_image i{};
    i.struct_size = sizeof(i);
    if (a.info(data.data(), data.size(), &i)) return "info: " + to_utf8(a.error());
    const bool alpha = i.flags & UWU_HAS_ALPHA;
    Picture ref;
    if (i.payload == UWU_PAYLOAD_JPEG) {
        uint8_t* j = nullptr;
        size_t n = 0;
        if (a.unpack_jpeg(data.data(), data.size(), &j, &n)) return "unpack: " + to_utf8(a.error());
        const HRESULT hr = wic_decode(j, n, &CLSID_WICJpegDecoder, ref);
        a.free(j);
        if (FAILED(hr)) return "reference JPEG decode failed";
    } else {
        uwu_image o{};
        o.struct_size = sizeof(o);
        if (a.decode(data.data(), data.size(), 0, kMaxPixels, UWU_DECODE_8BIT | UWU_DECODE_BGR | (alpha ? UWU_DECODE_RGBA : UWU_DECODE_RGB), &o)) return "decode: " + to_utf8(a.error());
        ref.px = std::shared_ptr<uint8_t>(o.pixels, a.free);
        ref.w = o.width;
        ref.h = o.height;
        ref.ch = o.channels;
    }

    ComPtr<IClassFactory> cf;
    ComPtr<IWICBitmapDecoder> dec;
    ComPtr<IWICBitmapFrameDecode> f;
    ComPtr<IStream> st;
    DWORD cap = 0;
    UINT frames = 0, w = 0, h = 0;
    WICPixelFormatGUID pf{};
    *st.put() = SHCreateMemStream(data.data(), UINT(data.size()));
    if (FAILED(get(kDecoder, IID_PPV_ARGS(cf.put()))) || FAILED(cf->CreateInstance(nullptr, IID_PPV_ARGS(dec.put())))) return "cannot create the decoder";
    if (FAILED(dec->QueryCapability(st.get(), &cap)) || cap != WICBitmapDecoderCapabilityCanDecodeAllImages) return "QueryCapability";
    if (FAILED(dec->Initialize(st.get(), WICDecodeMetadataCacheOnDemand)) || FAILED(dec->GetFrameCount(&frames)) || frames != 1 || FAILED(dec->GetFrame(0, f.put()))) return "Initialize/GetFrame";
    if (FAILED(f->GetSize(&w, &h)) || FAILED(f->GetPixelFormat(&pf)) || int(w) != ref.w || int(h) != ref.h ||
        !IsEqualGUID(pf, alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR)) return "size or pixel format";
    const UINT ch = alpha ? 4 : 3, stride = ((w * ch + 3) & ~3u) + 8;  // padded rows, as other programs ask for
    Bytes px(size_t(stride) * h);
    if (FAILED(f->CopyPixels(nullptr, stride, UINT(px.size()), px.data()))) return "CopyPixels";
    for (UINT y = 0; y < h; ++y) if (std::memcmp(&px[size_t(y) * stride], ref.px.get() + size_t(y) * w * ch, size_t(w) * ch)) return "pixels differ in row " + std::to_string(y);
    if (w >= 8 && h >= 8) {
        const WICRect rc{3, 2, 5, 4};
        Bytes part(5 * 4 * ch);
        if (FAILED(f->CopyPixels(&rc, 5 * ch, UINT(part.size()), part.data()))) return "CopyPixels of a part";
        for (UINT y = 0; y < 4; ++y) if (std::memcmp(&part[y * 5 * ch], ref.px.get() + (size_t(y + 2) * w + 3) * ch, 5 * ch)) return "part differs";
    }
    return thumbnail_ok(get, data, ref.w, ref.h, alpha) ? "" : "thumbnail";
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HMODULE m = LoadLibraryExW((dir_of(module_path(nullptr)) + L"\\uwu_wic.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    GetClass get = nullptr;
    const Api* a = api();
    if (argc < 2 || !m || !load_sym(m, "DllGetClassObject", get) || !a) {
        std::printf("Usage: wic_selftest.exe <file.uwu>...  (uwu_wic.dll and codec_native.dll must be next to it)\n");
        return 2;
    }
    int bad = 0;
    for (int i = 1; i < argc; ++i) {
        Bytes data;
        std::wstring err;
        const std::string e = read_file(argv[i], data, err) ? test(get, *a, data) : to_utf8(err);
        bad += !e.empty();
        std::printf("[%s] %s%s%s\n", e.empty() ? "PASS" : "FAIL", to_utf8(name_of(argv[i])).c_str(), e.empty() ? "" : ": ", e.c_str());
    }
    std::printf("%d of %d passed\n", argc - 1 - bad, argc - 1);
    return bad != 0;
}
