#include "uwu_core.hpp"
#include "uwu_reg.hpp"

#include <propsys.h>
#include <shlobj.h>
#include <thumbcache.h>

#include <new>

using uwu::ComPtr;
using uwu::Picture;

namespace {

// Fresh unique GUIDs for the UWU WIC decoder.
// CLSID_UwuDecoder:        {F78FF5F0-05B6-44D5-8C3F-D6A7E24C50A7}
constexpr CLSID kClsidUwuDecoder = {
    0xf78ff5f0, 0x05b6, 0x44d5, {0x8c, 0x3f, 0xd6, 0xa7, 0xe2, 0x4c, 0x50, 0xa7}
};

// GUID_ContainerFormatUwu: {B4D0FA47-ADFB-4BCF-A461-0151828ADB3D}
constexpr GUID kContainerFormatUwu = {
    0xb4d0fa47, 0xadfb, 0x4bcf, {0xa4, 0x61, 0x01, 0x51, 0x82, 0x8a, 0xdb, 0x3d}
};

// CLSID_UwuThumbProvider:  {3E9A74E2-8C41-4F2A-9D1B-6A2C5E8F4B10}
constexpr CLSID kClsidUwuThumbProvider = {
    0x3e9a74e2, 0x8c41, 0x4f2a, {0x9d, 0x1b, 0x6a, 0x2c, 0x5e, 0x8f, 0x4b, 0x10}
};

constexpr IID kIidThumbnailProvider = {
    0xe357fccd, 0xa995, 0x4576, {0xb0, 0x1f, 0x23, 0x46, 0x30, 0x15, 0x4e, 0x96}
};

constexpr uint64_t kMaxStreamBytes = 128ULL * 1024ULL * 1024ULL; // 128 MB safety cap

HMODULE g_hModule = nullptr;
LONG g_objCount = 0;
LONG g_lockCount = 0;

HRESULT read_at(IStream* stream, uint64_t offset, uint8_t* dst, ULONG count, ULONG* out_read) {
    if (!stream || !dst || !out_read) return E_INVALIDARG;
    *out_read = 0;
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    HRESULT hr = stream->Seek(li, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;

    ULONG total = 0;
    while (total < count) {
        ULONG got = 0;
        hr = stream->Read(dst + total, count - total, &got);
        if (FAILED(hr)) return hr;
        total += got;
        if (got == 0 || hr == S_FALSE) break;
    }
    *out_read = total;
    return S_OK;
}

// The first bytes of the stream, at most n.
HRESULT read_stream_start(IStream* stream, std::vector<uint8_t>& out, size_t n) {
    LARGE_INTEGER zero{};
    HRESULT hr = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    try { out.resize(n); } catch (...) { return E_OUTOFMEMORY; }
    size_t at = 0;
    for (ULONG got = 1; at < n && got; at += got) {
        got = 0;
        if (FAILED(hr = stream->Read(out.data() + at, ULONG(n - at), &got))) return hr;
    }
    out.resize(at);
    return S_OK;
}

HRESULT read_stream_all(IStream* stream, std::vector<uint8_t>& out) {
    if (!stream) return E_INVALIDARG;
    out.clear();

    STATSTG stat{};
    if (SUCCEEDED(stream->Stat(&stat, STATFLAG_NONAME))) {
        uint64_t sz = stat.cbSize.QuadPart;
        if (sz > kMaxStreamBytes) {
            return E_OUTOFMEMORY;
        }
        if (sz > 0) {
            try {
                out.reserve(static_cast<size_t>(sz));
            } catch (...) {
                return E_OUTOFMEMORY;
            }
        }
    }

    LARGE_INTEGER zero{};
    HRESULT hr = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;

    constexpr ULONG kChunk = 1024u * 1024u;
    std::unique_ptr<uint8_t[]> tmp(new (std::nothrow) uint8_t[kChunk]);
    if (!tmp) return E_OUTOFMEMORY;
    for (;;) {
        ULONG got = 0;
        hr = stream->Read(tmp.get(), kChunk, &got);
        if (FAILED(hr)) return hr;
        if (got > 0) {
            if (static_cast<uint64_t>(out.size()) + got > kMaxStreamBytes) {
                out.clear();
                return E_OUTOFMEMORY;
            }
            try {
                out.insert(out.end(), tmp.get(), tmp.get() + got);
            } catch (...) {
                out.clear();
                return E_OUTOFMEMORY;
            }
        }
        if (got == 0 || hr == S_FALSE) break;
    }
    return S_OK;
}

HRESULT decode_uwu_stream(IStream* stream, std::shared_ptr<Picture>& out, const uwu::DecodeOptions& opt = {}) {
    const uwu::Api* api = uwu::api(g_hModule);
    if (!api) return WINCODEC_ERR_COMPONENTNOTFOUND;
    std::vector<uint8_t> raw;
    HRESULT hr = read_stream_all(stream, raw);
    if (FAILED(hr)) return hr;
    try {
        auto pic = std::make_shared<Picture>();
        hr = uwu::decode(*api, raw.data(), raw.size(), opt, *pic);
        if (SUCCEEDED(hr)) out = std::move(pic);
        return hr;
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

// The small preview in the file, or null.
std::shared_ptr<Picture> load_preview(IStream* stream) {
    const uwu::Api* api = uwu::api(g_hModule);
    std::vector<uint8_t> raw;
    if (!api || FAILED(read_stream_start(stream, raw, uwu::kPreviewBytes))) return nullptr;
    try {
        auto pic = std::make_shared<Picture>();
        return uwu::decode_preview(*api, raw.data(), raw.size(), *pic) ? pic : nullptr;
    } catch (...) {
        return nullptr;
    }
}

class UwuThumbnailProvider final : public IInitializeWithStream, public IThumbnailProvider {
public:
    UwuThumbnailProvider() {
        InitializeSRWLock(&m_lock);
        InterlockedIncrement(&g_objCount);
    }
    ~UwuThumbnailProvider() {
        InterlockedDecrement(&g_objCount);
    }

    UwuThumbnailProvider(const UwuThumbnailProvider&) = delete;
    UwuThumbnailProvider& operator=(const UwuThumbnailProvider&) = delete;

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IInitializeWithStream)) {
            *ppv = static_cast<IInitializeWithStream*>(this);
            AddRef();
            return S_OK;
        }
        if (IsEqualIID(riid, kIidThumbnailProvider)) {
            *ppv = static_cast<IThumbnailProvider*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }
    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (r == 0) delete this;
        return r;
    }

    IFACEMETHODIMP Initialize(IStream* pstream, DWORD /*grfMode*/) override {
        if (!pstream) return E_INVALIDARG;
        AcquireSRWLockExclusive(&m_lock);
        if (m_stream) {
            ReleaseSRWLockExclusive(&m_lock);
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        pstream->AddRef();
        m_stream.attach(pstream);
        ReleaseSRWLockExclusive(&m_lock);
        return S_OK;
    }

    IFACEMETHODIMP GetThumbnail(UINT cx, HBITMAP* phbmp, WTS_ALPHATYPE* pdwAlpha) override {
        if (!phbmp || !pdwAlpha) return E_INVALIDARG;
        *phbmp = nullptr;
        *pdwAlpha = WTSAT_UNKNOWN;
        if (cx == 0) return E_INVALIDARG;

        ComPtr<IStream> st;
        AcquireSRWLockShared(&m_lock);
        if (m_stream) {
            m_stream->AddRef();
            st.attach(m_stream.get());
        }
        ReleaseSRWLockShared(&m_lock);
        if (!st) return E_UNEXPECTED;

        // The preview stored in the file is quick. The whole picture is better when the preview is too small or has
        // lost its transparency, but large pictures are refused, and then the preview still serves.
        std::shared_ptr<Picture> img = load_preview(st.get());
        const int need = img ? std::min({int(std::min(cx, 4096u)), std::max(img->fullW, img->fullH), uwu::kPreviewSide}) : 0;
        if (!img || img->alpha || std::max(img->w, img->h) < need) {
            uwu::DecodeOptions opt;
            opt.preview = true;
            std::shared_ptr<Picture> whole;
            const HRESULT hr = decode_uwu_stream(st.get(), whole, opt);
            if (SUCCEEDED(hr)) img = std::move(whole);
            else if (!img) return hr;
        }

        Picture small;
        const UINT sw = UINT(img->w), sh = UINT(img->h);
        UINT tw = sw, th = sh;
        if (sw > cx || sh > cx) {
            if (sw >= sh) {
                tw = cx;
                th = std::max(1U, static_cast<UINT>((uint64_t(sh) * cx + sw / 2) / sw));
            } else {
                th = cx;
                tw = std::max(1U, static_cast<UINT>((uint64_t(sw) * cx + sh / 2) / sh));
            }
        }
        small.w = int(tw);
        small.h = int(th);
        small.ch = 4;
        small.orientation = img->orientation;
        small.px = uwu::alloc_px(uint64_t(tw) * th * 4);
        if (!small.px) return E_OUTOFMEMORY;

        // Area average, weighted by alpha. The result has straight alpha, like Windows' own PNG thumbnails.
        const UINT ch = UINT(img->ch);
        for (UINT y = 0; y < th; ++y) {
            const UINT y0 = UINT(uint64_t(y) * sh / th), y1 = std::max(y0 + 1, UINT(uint64_t(y + 1) * sh / th));
            uint8_t* d = small.px.get() + size_t(y) * tw * 4;
            for (UINT x = 0; x < tw; ++x, d += 4) {
                const UINT x0 = UINT(uint64_t(x) * sw / tw), x1 = std::max(x0 + 1, UINT(uint64_t(x + 1) * sw / tw));
                uint64_t c[3] = {0, 0, 0}, al = 0;
                for (UINT sy = y0; sy < y1; ++sy) {
                    const uint8_t* p = img->px.get() + size_t(sy) * img->stride() + size_t(x0) * ch;
                    for (UINT sx = x0; sx < x1; ++sx, p += ch) {
                        const uint32_t a = ch == 4 ? p[3] : 255;
                        c[0] += p[0] * a; c[1] += p[1] * a; c[2] += p[2] * a;
                        al += a;
                    }
                }
                const uint64_t n = uint64_t(y1 - y0) * (x1 - x0);
                for (int k = 0; k < 3; ++k) d[k] = al ? uint8_t((c[k] + al / 2) / al) : 0;
                d[3] = uint8_t((al + n / 2) / n);
            }
        }
        img.reset();
        if (!uwu::make_upright(small)) return E_OUTOFMEMORY;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = small.w;
        bmi.bmiHeader.biHeight = -small.h; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP hbmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbmp || !bits) {
            if (hbmp) DeleteObject(hbmp);
            return E_OUTOFMEMORY;
        }
        std::memcpy(bits, small.px.get(), small.stride() * size_t(small.h));
        *phbmp = hbmp;
        *pdwAlpha = ch == 4 ? WTSAT_ARGB : WTSAT_RGB;
        return S_OK;
    }

private:
    LONG m_refCount = 1;
    SRWLOCK m_lock{};
    ComPtr<IStream> m_stream;
};

class UwuBitmapFrameDecode final : public IWICBitmapFrameDecode {
public:
    explicit UwuBitmapFrameDecode(std::shared_ptr<const Picture> img)
        : m_img(std::move(img)) {
        InterlockedIncrement(&g_objCount);
    }

    ~UwuBitmapFrameDecode() {
        InterlockedDecrement(&g_objCount);
    }

    UwuBitmapFrameDecode(const UwuBitmapFrameDecode&) = delete;
    UwuBitmapFrameDecode& operator=(const UwuBitmapFrameDecode&) = delete;

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) ||
            IsEqualIID(riid, IID_IWICBitmapSource) ||
            IsEqualIID(riid, IID_IWICBitmapFrameDecode)) {
            *ppv = static_cast<IWICBitmapFrameDecode*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (r == 0) delete this;
        return r;
    }

    // IWICBitmapSource
    IFACEMETHODIMP GetSize(UINT* puiWidth, UINT* puiHeight) override {
        if (!puiWidth || !puiHeight) return E_INVALIDARG;
        *puiWidth = UINT(m_img->w);
        *puiHeight = UINT(m_img->h);
        return S_OK;
    }

    IFACEMETHODIMP GetPixelFormat(WICPixelFormatGUID* pPixelFormat) override {
        if (!pPixelFormat) return E_INVALIDARG;
        *pPixelFormat = m_img->ch == 4 ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
        return S_OK;
    }

    IFACEMETHODIMP GetResolution(double* pDpiX, double* pDpiY) override {
        if (!pDpiX || !pDpiY) return E_INVALIDARG;
        *pDpiX = m_img->dpiX;
        *pDpiY = m_img->dpiY;
        return S_OK;
    }

    IFACEMETHODIMP CopyPalette(IWICPalette* /*pIPalette*/) override {
        return WINCODEC_ERR_PALETTEUNAVAILABLE;
    }

    IFACEMETHODIMP CopyPixels(const WICRect* prc, UINT cbStride, UINT cbBufferSize, BYTE* pbBuffer) override {
        if (!pbBuffer) return E_INVALIDARG;

        UINT x = 0, y = 0, w = UINT(m_img->w), h = UINT(m_img->h);
        if (prc) {
            if (prc->X < 0 || prc->Y < 0 || prc->Width < 0 || prc->Height < 0) {
                return E_INVALIDARG;
            }
            if (static_cast<uint64_t>(prc->X) + static_cast<uint64_t>(prc->Width) > UINT(m_img->w) ||
                static_cast<uint64_t>(prc->Y) + static_cast<uint64_t>(prc->Height) > UINT(m_img->h)) {
                return E_INVALIDARG;
            }
            x = static_cast<UINT>(prc->X);
            y = static_cast<UINT>(prc->Y);
            w = static_cast<UINT>(prc->Width);
            h = static_cast<UINT>(prc->Height);
        }

        if (w == 0 || h == 0) return S_OK;

        const uint64_t pixelBytes = uint64_t(m_img->ch);
        uint64_t rowBytes = static_cast<uint64_t>(w) * pixelBytes;
        if (static_cast<uint64_t>(cbStride) < rowBytes) {
            return E_INVALIDARG;
        }
        uint64_t required = static_cast<uint64_t>(h - 1) * static_cast<uint64_t>(cbStride) + rowBytes;
        if (required > static_cast<uint64_t>(cbBufferSize)) {
            return WINCODEC_ERR_INSUFFICIENTBUFFER;
        }

        const uint64_t srcStride = m_img->stride();
        const uint8_t* srcBase = m_img->px.get();
        for (UINT row = 0; row < h; ++row) {
            const uint8_t* srcRow = srcBase + (static_cast<uint64_t>(y + row) * srcStride) + static_cast<uint64_t>(x) * pixelBytes;
            uint8_t* dstRow = pbBuffer + static_cast<uint64_t>(row) * static_cast<uint64_t>(cbStride);
            std::memcpy(dstRow, srcRow, static_cast<size_t>(rowBytes));
        }
        return S_OK;
    }

    // IWICBitmapFrameDecode
    IFACEMETHODIMP GetMetadataQueryReader(IWICMetadataQueryReader** ppIMetadataQueryReader) override {
        if (ppIMetadataQueryReader) *ppIMetadataQueryReader = nullptr;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }

    // The embedded ICC profile, if any, so that colour-managed programs show the right colours.
    IFACEMETHODIMP GetColorContexts(UINT cCount, IWICColorContext** ppIColorContexts, UINT* pcActualCount) override {
        if (!pcActualCount) return E_INVALIDARG;
        const uwu::Bytes& icc = m_img->meta.icc;
        *pcActualCount = uwu::icc_is_rgb(icc) ? 1 : 0;
        if (!*pcActualCount || !cCount || !ppIColorContexts) return S_OK;
        if (!ppIColorContexts[0]) return E_INVALIDARG;
        return ppIColorContexts[0]->InitializeFromMemory(icc.data(), UINT(icc.size()));
    }

    IFACEMETHODIMP GetThumbnail(IWICBitmapSource** ppIThumbnail) override {
        if (ppIThumbnail) *ppIThumbnail = nullptr;
        return WINCODEC_ERR_CODECNOTHUMBNAIL;
    }

private:
    LONG m_refCount = 1;
    std::shared_ptr<const Picture> m_img;
};

class UwuBitmapDecoder final : public IWICBitmapDecoder {
public:
    UwuBitmapDecoder() {
        InitializeSRWLock(&m_lock);
        InterlockedIncrement(&g_objCount);
    }

    ~UwuBitmapDecoder() {
        InterlockedDecrement(&g_objCount);
    }

    UwuBitmapDecoder(const UwuBitmapDecoder&) = delete;
    UwuBitmapDecoder& operator=(const UwuBitmapDecoder&) = delete;

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IWICBitmapDecoder)) {
            *ppv = static_cast<IWICBitmapDecoder*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (r == 0) delete this;
        return r;
    }

    // IWICBitmapDecoder
    IFACEMETHODIMP QueryCapability(IStream* pIStream, DWORD* pdwCapability) override {
        if (!pIStream || !pdwCapability) return E_INVALIDARG;
        *pdwCapability = 0;

        LARGE_INTEGER zero{};
        ULARGE_INTEGER origPos{};
        bool havePos = SUCCEEDED(pIStream->Seek(zero, STREAM_SEEK_CUR, &origPos));

        auto restorePos = [&]() {
            if (havePos) {
                LARGE_INTEGER restore{};
                restore.QuadPart = static_cast<LONGLONG>(origPos.QuadPart);
                pIStream->Seek(restore, STREAM_SEEK_SET, nullptr);
            }
        };

        uint8_t hdr[16]{};
        ULONG got = 0;
        HRESULT hr = read_at(pIStream, 0, hdr, sizeof(hdr), &got);
        if (FAILED(hr)) {
            restorePos();
            return hr;
        }

        if (uwu::is_uwu(hdr, got)) *pdwCapability = WICBitmapDecoderCapabilityCanDecodeAllImages;

        restorePos();
        return S_OK;
    }

    IFACEMETHODIMP Initialize(IStream* pIStream, WICDecodeOptions /*cacheOptions*/) override {
        if (!pIStream) return E_INVALIDARG;
        std::shared_ptr<Picture> decoded;
        HRESULT hr = decode_uwu_stream(pIStream, decoded);
        if (FAILED(hr)) return hr;

        AcquireSRWLockExclusive(&m_lock);
        m_image = std::move(decoded);
        ReleaseSRWLockExclusive(&m_lock);
        return S_OK;
    }

    IFACEMETHODIMP GetContainerFormat(GUID* pguidContainerFormat) override {
        if (!pguidContainerFormat) return E_INVALIDARG;
        *pguidContainerFormat = kContainerFormatUwu;
        return S_OK;
    }

    IFACEMETHODIMP GetDecoderInfo(IWICBitmapDecoderInfo** ppIDecoderInfo) override {
        if (!ppIDecoderInfo) return E_INVALIDARG;
        *ppIDecoderInfo = nullptr;

        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(factory.put()));
        if (FAILED(hr)) return hr;

        ComPtr<IWICComponentInfo> info;
        hr = factory->CreateComponentInfo(kClsidUwuDecoder, info.put());
        if (FAILED(hr)) return hr;

        return info->QueryInterface(IID_PPV_ARGS(ppIDecoderInfo));
    }

    IFACEMETHODIMP CopyPalette(IWICPalette* /*pIPalette*/) override {
        return WINCODEC_ERR_PALETTEUNAVAILABLE;
    }

    IFACEMETHODIMP GetMetadataQueryReader(IWICMetadataQueryReader** ppIMetadataQueryReader) override {
        if (ppIMetadataQueryReader) *ppIMetadataQueryReader = nullptr;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }

    IFACEMETHODIMP GetPreview(IWICBitmapSource** ppIBitmapSource) override {
        if (ppIBitmapSource) *ppIBitmapSource = nullptr;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }

    IFACEMETHODIMP GetColorContexts(UINT /*cCount*/, IWICColorContext** /*ppIColorContexts*/, UINT* pcActualCount) override {
        if (pcActualCount) *pcActualCount = 0;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }

    IFACEMETHODIMP GetThumbnail(IWICBitmapSource** ppIThumbnail) override {
        if (ppIThumbnail) *ppIThumbnail = nullptr;
        return WINCODEC_ERR_CODECNOTHUMBNAIL;
    }

    IFACEMETHODIMP GetFrameCount(UINT* pCount) override {
        if (!pCount) return E_INVALIDARG;
        AcquireSRWLockShared(&m_lock);
        bool ready = (m_image != nullptr);
        ReleaseSRWLockShared(&m_lock);
        if (!ready) {
            *pCount = 0;
            return WINCODEC_ERR_NOTINITIALIZED;
        }
        *pCount = 1;
        return S_OK;
    }

    IFACEMETHODIMP GetFrame(UINT index, IWICBitmapFrameDecode** ppIBitmapFrame) override {
        if (!ppIBitmapFrame) return E_INVALIDARG;
        *ppIBitmapFrame = nullptr;

        AcquireSRWLockShared(&m_lock);
        std::shared_ptr<const Picture> img = m_image;
        ReleaseSRWLockShared(&m_lock);

        if (!img) return WINCODEC_ERR_NOTINITIALIZED;
        if (index != 0) return WINCODEC_ERR_FRAMEMISSING;

        UwuBitmapFrameDecode* frame = new (std::nothrow) UwuBitmapFrameDecode(std::move(img));
        if (!frame) return E_OUTOFMEMORY;
        *ppIBitmapFrame = frame;
        return S_OK;
    }

private:
    LONG m_refCount = 1;
    SRWLOCK m_lock{};
    std::shared_ptr<const Picture> m_image;
};

class UwuClassFactory final : public IClassFactory {
public:
    explicit UwuClassFactory(bool isThumb) : m_isThumb(isThumb) { InterlockedIncrement(&g_objCount); }
    ~UwuClassFactory() { InterlockedDecrement(&g_objCount); }

    UwuClassFactory(const UwuClassFactory&) = delete;
    UwuClassFactory& operator=(const UwuClassFactory&) = delete;

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    IFACEMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (r == 0) delete this;
        return r;
    }

    // IClassFactory
    IFACEMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter != nullptr) return CLASS_E_NOAGGREGATION;

        if (m_isThumb) {
            UwuThumbnailProvider* tp = new (std::nothrow) UwuThumbnailProvider();
            if (!tp) return E_OUTOFMEMORY;
            HRESULT hr = tp->QueryInterface(riid, ppvObject);
            tp->Release();
            return hr;
        }

        UwuBitmapDecoder* dec = new (std::nothrow) UwuBitmapDecoder();
        if (!dec) return E_OUTOFMEMORY;

        HRESULT hr = dec->QueryInterface(riid, ppvObject);
        dec->Release();
        return hr;
    }

    IFACEMETHODIMP LockServer(BOOL fLock) override {
        if (fLock) {
            InterlockedIncrement(&g_lockCount);
        } else {
            InterlockedDecrement(&g_lockCount);
        }
        return S_OK;
    }

private:
    LONG m_refCount = 1;
    bool m_isThumb = false;
};

// What `regsvr32 uwu_wic.dll` writes for the current user. UwU-Setup.exe writes the same and more.
uwu::RegList registration() {
    const std::wstring dll = uwu::module_path(g_hModule);
    uwu::RegList r;
    uwu::reg_decoder(r, dll);
    uwu::reg_file_type(r, uwu::dir_of(dll), true);
    return r;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    bool isThumb = false;
    if (IsEqualCLSID(rclsid, kClsidUwuDecoder)) {
        isThumb = false;
    } else if (IsEqualCLSID(rclsid, kClsidUwuThumbProvider)) {
        isThumb = true;
    } else {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    UwuClassFactory* factory = new (std::nothrow) UwuClassFactory(isThumb);
    if (!factory) return E_OUTOFMEMORY;

    HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (g_objCount == 0 && g_lockCount == 0) ? S_OK : S_FALSE;
}

extern "C" HRESULT __stdcall DllRegisterServer() {
    for (const auto& x : registration().v)
        if (LSTATUS e = uwu::reg_write(HKEY_CURRENT_USER, x)) return HRESULT_FROM_WIN32(e);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

extern "C" HRESULT __stdcall DllUnregisterServer() {
    const auto r = registration();
    for (auto x = r.v.rbegin(); x != r.v.rend(); ++x) {
        uwu::reg_delete_value(HKEY_CURRENT_USER, x->key, x->name);
        // Remove the key and its parents while they are empty; anything another program added stays.
        for (std::wstring k = x->key; k.size() > uwu::kCls.size() && uwu::reg_key_empty(HKEY_CURRENT_USER, k); k = uwu::dir_of(k))
            RegDeleteKeyExW(HKEY_CURRENT_USER, k.c_str(), KEY_WOW64_64KEY, 0);
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}
