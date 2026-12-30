"""Python interface to codec_native: read and write .uwu images, animations and packed JPEG files.

    blob = encode(img, q=12)                    # lossy; img is a uint8 array (H, W), (H, W, 2), (H, W, 3) or (H, W, 4)
    blob = encode(img, lossless=True)           # exact; uint8 or uint16
    img  = decode(blob)

Arrays without a channel axis are gray; two channels are gray+alpha. Errors raise ValueError.
"""
import ctypes
import os
import struct
import sys

import numpy as np

_LIB_NAME = (
    "codec_native.dll" if sys.platform == "win32"
    else "codec_native.dylib" if sys.platform == "darwin"
    else "codec_native.so"
)
_DLL_PATH = os.environ.get("CODEC_NATIVE_LIB") or os.path.join(os.path.dirname(os.path.abspath(__file__)), "cpp", _LIB_NAME)
if not os.path.isfile(_DLL_PATH):
    raise RuntimeError(f"Missing C++ library: {_DLL_PATH}. Run cpp/build.ps1 first.")

_lib = ctypes.CDLL(_DLL_PATH)
_i32, _u32, _u64, _vp = ctypes.c_int32, ctypes.c_uint32, ctypes.c_uint64, ctypes.c_void_p


class _Image(ctypes.Structure):  # uwu_image in cpp/uwu_any.h
    _fields_ = [("struct_size", _u32)] + [(n, _i32) for n in (
        "width", "height", "channels", "bit_depth", "frame_count", "loop_count", "frame_index", "duration_ms",
        "payload")] + [("flags", _u32)] + [(n, _i32) for n in (
            "orientation", "tile_width", "tile_height", "full_width", "full_height")] + [
        ("cicp", ctypes.c_uint8 * 4), ("reserved", _u32), ("stride", _u64), ("size", _u64), ("pixels", _vp)]


class _Params(ctypes.Structure):  # uwu_encode_params
    _fields_ = [("struct_size", _u32)] + [(n, _i32) for n in (
        "width", "height", "channels", "bit_depth", "lossless")] + [("q", ctypes.c_double)] + [(n, _i32) for n in (
            "preset", "tune", "threads", "tile_size", "preview", "verify", "frame_count", "loop_count", "has_cicp")] + [
        ("cicp", ctypes.c_uint8 * 4), ("reserved", _u32), ("durations_ms", ctypes.POINTER(_i32)),
        ("icc", ctypes.c_char_p), ("icc_size", _u64), ("exif", ctypes.c_char_p), ("exif_size", _u64),
        ("xmp", ctypes.c_char_p), ("xmp_size", _u64), ("mdcv", ctypes.c_char_p), ("clli", ctypes.c_char_p),
        ("advanced", ctypes.c_char_p)]


_lib.codec_last_error.restype = ctypes.c_char_p
_lib.codec_version.restype = ctypes.c_char_p
_lib.codec_free.argtypes = [_vp]
_OUT = [ctypes.POINTER(_vp), ctypes.POINTER(ctypes.c_size_t)]
_BUF = [ctypes.c_char_p, ctypes.c_size_t]
_IMG = [ctypes.POINTER(_Image)]
_lib.uwu_encode_c.argtypes = [ctypes.POINTER(_Params), _vp] + _OUT
_lib.uwu_info_any_c.argtypes = _BUF + _IMG
_lib.uwu_decode_any_c.argtypes = _BUF + [ctypes.c_int, _u64, _u32] + _IMG
_lib.uwu_decode_region_c.argtypes = _BUF + [ctypes.c_int] * 4 + [_u64, _u32] + _IMG
_lib.uwu_decode_preview_c.argtypes = _BUF + [_u32] + _IMG
_lib.uwu_anim_open_c.argtypes = _BUF + [_u64, _u32, ctypes.POINTER(_vp)] + _IMG
_lib.uwu_anim_next_c.argtypes = [_vp] + _IMG
_lib.uwu_anim_close_c.argtypes = [_vp]
_lib.uwu_anim_close_c.restype = None
_lib.uwu_pack_jpeg_c.argtypes = _lib.uwu_unpack_jpeg_c.argtypes = _lib.uwu_jpeg_metadata_c.argtypes = _BUF + _OUT
_lib.uwu_get_chunk_c.argtypes = _BUF + [ctypes.c_char_p] + _OUT

_FLAG_NAMES = ("alpha", "icc", "exif", "xmp", "cicp", "preview", "tiled", "animated")
_PAYLOADS = ("unknown", "lossy", "lossless", "lossless-deep", "jpeg")
_PRESETS = {"default": 0, "fast": 1, "realtime": 2}


class NeedMoreData(ValueError):
    """The preview is not complete yet: read more of the file and try again."""


def version():
    """Version text of the native library."""
    return _lib.codec_version().decode()


def last_error_code():
    """0 OK, -1 bad argument, -2 damaged or refused, -3 out of memory, -4 internal, -5 more data needed."""
    return int(_lib.codec_last_error_code())


def _check(rc):
    if rc != 0:
        kind = NeedMoreData if last_error_code() == -5 else ValueError
        raise kind(_lib.codec_last_error().decode(errors="replace"))


def _bytes(b):
    if not isinstance(b, (bytes, bytearray, memoryview)):
        raise ValueError("need a bytes-like object")
    return bytes(b)


def _take(fn, *args):
    p, n = _vp(), ctypes.c_size_t()
    _check(fn(*args, ctypes.byref(p), ctypes.byref(n)))
    if not p.value:
        return None
    try:
        return ctypes.string_at(p.value, n.value)
    finally:
        _lib.codec_free(p)


def _image():
    im = _Image()
    im.struct_size = ctypes.sizeof(_Image)
    return im


def _array(im):
    """Copies the pixels into an array and frees them."""
    try:
        dtype = np.uint16 if im.bit_depth > 8 else np.uint8
        out = np.empty((im.height, im.width, im.channels), dtype)
        ctypes.memmove(out.ctypes.data, im.pixels, im.size)
    finally:
        _lib.codec_free(im.pixels)
    return out[:, :, 0] if im.channels == 1 else out


def _flags(mode, eight_bit, untrusted):
    if mode not in (None, "RGB", "RGBA"):
        raise ValueError('mode must be None, "RGB" or "RGBA"')
    return (1 if eight_bit else 0) | {None: 0, "RGBA": 2, "RGB": 4}[mode] | (32 if untrusted else 0)


def _params(arr, bit_depth, q, lossless, preset, psnr, threads, tile, preview, verify, icc, exif, xmp, cicp, mdcv,
            clli, advanced):
    """arr is (H, W, C). Returns the struct; the caller keeps arr alive."""
    if arr.dtype == np.uint8:
        if bit_depth not in (None, 8):
            raise ValueError("more than 8 bits per sample need a uint16 array")
        depth = 8
    elif arr.dtype == np.uint16:
        depth = 16 if bit_depth is None else int(bit_depth)
        if not 9 <= depth <= 16:
            raise ValueError("bit_depth must be 9 to 16 for a uint16 array")
    else:
        raise ValueError("img must be a uint8 or uint16 array")
    if preset not in _PRESETS:
        raise ValueError(f"preset must be one of {', '.join(_PRESETS)}")
    p = _Params()
    p.struct_size = ctypes.sizeof(_Params)
    p.height, p.width, p.channels = arr.shape
    p.bit_depth, p.lossless, p.q = depth, int(bool(lossless)), float(q)
    p.preset, p.tune, p.threads = _PRESETS[preset], int(bool(psnr)), int(threads)
    p.tile_size, p.preview, p.verify = int(tile), int(preview), int(bool(verify))
    for name, data in (("icc", icc), ("exif", exif), ("xmp", xmp)):
        if data:
            setattr(p, name, _bytes(data))
            setattr(p, name + "_size", len(data))
    if cicp is not None:
        p.has_cicp, p.cicp = 1, (ctypes.c_uint8 * 4)(*cicp)
    if mdcv is not None:
        r, g, b, w, lum_max, lum_min = mdcv
        p.mdcv = struct.pack("<8H2I", *(round(v / 0.00002) for xy in (r, g, b, w) for v in xy),
                             round(lum_max * 10000), round(lum_min * 10000))
    if clli is not None:
        p.clli = struct.pack("<2I", *(round(v * 10000) for v in clli))
    if advanced:
        p.advanced = advanced.encode()
    return p


def _pixels(img):
    if not isinstance(img, np.ndarray) or img.ndim not in (2, 3):
        raise ValueError("img must be a (H, W) or (H, W, C) numpy array")
    arr = np.ascontiguousarray(img if img.ndim == 3 else img[:, :, None])
    if not 1 <= arr.shape[2] <= 4 or arr.size == 0:
        raise ValueError("img must have 1 to 4 channels and at least one pixel")
    return arr


def encode(img, q=12, lossless=False, *, preset="default", psnr=False, threads=0, tile=0, preview=0, verify=False,
           bit_depth=None, icc=None, exif=None, xmp=None, cicp=None, mdcv=None, clli=None, advanced=""):
    """Encode one image and return the .uwu file as bytes.

    img        uint8 array, or uint16 for 9 to 16 bits (lossless only; give bit_depth unless it is 16)
    q          lossy: quantizer, smaller = better quality and larger file (about 2 to 60)
    lossless   exact pixels. Alpha is always exact, also in lossy images
    preset     "default", "fast" or "realtime" (lossy only)
    psnr       lossy: lowest pixel error instead of best visual quality
    tile       store independent tiles of this size (multiple of 64) for fast decode_region()
               (lossy: use 512 or more and q up to about 20, or borders may show in smooth areas)
    preview    longest side of a small preview at the start of the file (16 to 1024)
    verify     decode the result again and raise if it is wrong
    icc, exif, xmp   metadata bytes (exif starts with b"II" or b"MM")
    cicp       (primaries, transfer, matrix, full_range), e.g. (9, 16, 0, 1) for BT.2020 PQ
    mdcv       ((rx, ry), (gx, gy), (bx, by), (wx, wy), max cd/m2, min cd/m2) of the mastering display
    clli       (MaxCLL, MaxFALL) in cd/m2
    advanced   "name=value,..." codec developer switches, see codec_any.cpp
    """
    arr = _pixels(img)
    p = _params(arr, bit_depth, q, lossless, preset, psnr, threads, tile, preview, verify, icc, exif, xmp, cicp, mdcv,
                clli, advanced)
    return _take(_lib.uwu_encode_c, ctypes.byref(p), arr.ctypes.data)


def encode_animation(frames, durations=100, loop=0, q=12, lossless=False, *, preset="default", psnr=False, threads=0,
                     preview=0, verify=False, icc=None, exif=None, xmp=None, cicp=None, advanced=""):
    """Encode uint8 frames of equal shape. durations: milliseconds, one number or one per frame. loop 0 = forever."""
    arr = np.stack([_pixels(f) for f in frames])
    p = _params(arr[0], None, q, lossless, preset, psnr, threads, 0, preview, verify, icc, exif, xmp, cicp, None, None,
                advanced)
    n = len(arr)
    d = [int(durations)] * n if np.isscalar(durations) else [int(round(v)) for v in durations]
    if len(d) != n:
        raise ValueError("need one duration per frame")
    p.frame_count, p.loop_count = n, int(loop)
    keep = (_i32 * n)(*d)
    p.durations_ms = keep
    return _take(_lib.uwu_encode_c, ctypes.byref(p), arr.ctypes.data)


def read_animation(path):
    """Read a GIF, APNG or animated WebP with Pillow. Returns (frames, durations in ms, loop count)."""
    from PIL import Image, ImageSequence
    with Image.open(path) as im:
        frames, durations = [], []
        for f in ImageSequence.Iterator(im):
            frames.append(np.array(f.convert("RGBA")))
            durations.append(f.info.get("duration", 100))
        loop = im.info.get("loop", 1 if im.format == "GIF" else 0)
    if all((f[:, :, 3] == 255).all() for f in frames):
        frames = [f[:, :, :3] for f in frames]
    return frames, durations, loop


def info(blob):
    """Size, type and metadata flags without decoding, as a dict."""
    b, im = _bytes(blob), _image()
    _check(_lib.uwu_info_any_c(b, len(b), ctypes.byref(im)))
    d = {k: getattr(im, k) for k in ("width", "height", "channels", "bit_depth", "frame_count", "loop_count",
                                     "duration_ms", "orientation", "tile_width", "tile_height")}
    d["payload"] = _PAYLOADS[im.payload]
    for i, name in enumerate(_FLAG_NAMES):
        d["has_" + name if i < 6 else name] = bool(im.flags >> i & 1)
    d["cicp"] = tuple(im.cicp) if d["has_cicp"] else None
    return d


def decode(blob, frame=0, *, mode=None, eight_bit=False, max_pixels=None, untrusted=False):
    """Decode an image, one animation frame or a packed JPEG file.

    mode        None keeps the stored channels; "RGB" and "RGBA" convert
    eight_bit   scale deeper samples to uint8 (a plain scale: HDR is not tone mapped)
    max_pixels  refuse larger images before memory is allocated
    untrusted   also refuse tiny files that claim a huge size; use it for thumbnails and downloads
    """
    b, im = _bytes(blob), _image()
    _check(_lib.uwu_decode_any_c(b, len(b), int(frame), int(max_pixels or 0), _flags(mode, eight_bit, untrusted),
                                 ctypes.byref(im)))
    return _array(im)


def decode_region(blob, x, y, width, height, *, mode=None, eight_bit=False, max_pixels=None, untrusted=False):
    """Decode a rectangle. Files encoded with tile=N decode only the tiles they need."""
    b, im = _bytes(blob), _image()
    _check(_lib.uwu_decode_region_c(b, len(b), int(x), int(y), int(width), int(height), int(max_pixels or 0),
                                    _flags(mode, eight_bit, untrusted), ctypes.byref(im)))
    return _array(im)


def decode_preview(blob, *, mode="RGB"):
    """Decode the small preview; blob may be just the first part of the file (NeedMoreData = read more)."""
    b, im = _bytes(blob), _image()
    _check(_lib.uwu_decode_preview_c(b, len(b), _flags(mode, True, False), ctypes.byref(im)))
    return _array(im)


def frames(blob, *, mode=None, max_pixels=None, untrusted=False):
    """Yield (array, duration in ms) for every frame. Still images give one."""
    b, h, im = _bytes(blob), _vp(), _image()
    _check(_lib.uwu_anim_open_c(b, len(b), int(max_pixels or 0), _flags(mode, False, untrusted), ctypes.byref(h),
                                ctypes.byref(im)))
    try:
        while True:
            im = _image()
            rc = _lib.uwu_anim_next_c(h, ctypes.byref(im))
            if rc == 1:
                return
            _check(rc)
            yield _array(im), im.duration_ms
    finally:
        _lib.uwu_anim_close_c(h)


def pack_jpeg(jpg):
    """Pack a JPEG file; unpack_jpeg() gives back exactly the same bytes."""
    b = _bytes(jpg)
    return _take(_lib.uwu_pack_jpeg_c, b, len(b))


def unpack_jpeg(blob):
    """The original JPEG file from a pack_jpeg() file."""
    b = _bytes(blob)
    return _take(_lib.uwu_unpack_jpeg_c, b, len(b))


def get_chunk(blob, name):
    """Raw chunk by its 4-character name ("iccp", "exif", "xmp ", "cicp", "mdcv", "clli"), or None."""
    b = _bytes(blob)
    return _take(_lib.uwu_get_chunk_c, b, len(b), name.encode("ascii"))


def jpeg_metadata(jpg):
    """ICC, EXIF and XMP of a JPEG file as a dict that can go straight into encode(img, **jpeg_metadata(jpg))."""
    b = _bytes(jpg)
    raw, pos, out = _take(_lib.uwu_jpeg_metadata_c, b, len(b)), 0, {}
    while pos < len(raw):
        name, n = raw[pos:pos + 4], int.from_bytes(raw[pos + 4:pos + 8], "little")
        out[{b"iccp": "icc", b"exif": "exif", b"xmp ": "xmp"}[name]] = raw[pos + 8:pos + 8 + n]
        pos += 8 + n
    return out
