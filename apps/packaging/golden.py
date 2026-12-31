"""Checks that this build gives the same pixels and the same files as every other platform.

    python apps/packaging/golden.py [library]            compare with apps/packaging/golden.json (exit code 1 on a difference)
    python apps/packaging/golden.py [library] --update   write golden.json again, after samples_uwu or the format changed

library: codec_native.dll / .so / .dylib; default is the one in cpp/. Only the standard library is needed.

golden.json has SHA-256 values of
  samples: every file in samples_uwu, all frames decoded to 8-bit RGBA ("rgba8", also checked by the WebAssembly
           test) and with the stored bit depth and channels ("raw"); for a packed JPEG both are the .jpg file
  encoded: files made here from test pictures that use only integer arithmetic
"""
import ctypes as ct
import hashlib
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
GOLDEN = os.path.join(ROOT, "apps", "packaging", "golden.json")
SAMPLES = os.path.join(ROOT, "samples_uwu")
AS_8BIT, AS_RGBA, JPEG_BYTES = 1, 2, 16  # UWU_DECODE_* in cpp/uwu_any.h
IS_JPEG = 256

i32, u32, u64, ptr = ct.c_int32, ct.c_uint32, ct.c_uint64, ct.c_void_p


class Image(ct.Structure):  # uwu_image
    _fields_ = [("struct_size", u32)] + [(n, i32) for n in (
        "width", "height", "channels", "bit_depth", "frame_count", "loop_count", "frame_index", "duration_ms",
        "payload")] + [("flags", u32)] + [(n, i32) for n in (
            "orientation", "tile_width", "tile_height", "full_width", "full_height")] + [
        ("cicp", ct.c_uint8 * 4), ("reserved", u32), ("stride", u64), ("size", u64), ("pixels", ptr)]


class Params(ct.Structure):  # uwu_encode_params
    _fields_ = [("struct_size", u32)] + [(n, i32) for n in (
        "width", "height", "channels", "bit_depth", "lossless")] + [("q", ct.c_double)] + [(n, i32) for n in (
            "preset", "tune", "threads", "tile_size", "preview", "verify", "frame_count", "loop_count",
            "has_cicp")] + [("cicp", ct.c_uint8 * 4), ("reserved", u32), ("durations_ms", ptr),
        ("icc", ptr), ("icc_size", u64), ("exif", ptr), ("exif_size", u64), ("xmp", ptr), ("xmp_size", u64),
        ("mdcv", ptr), ("clli", ptr), ("advanced", ct.c_char_p)]


def load(path):
    lib = ct.CDLL(os.path.abspath(path))
    lib.codec_last_error.restype = ct.c_char_p
    lib.codec_free.argtypes = [ptr]
    lib.codec_free.restype = None
    lib.uwu_decode_any_c.argtypes = [ct.c_char_p, ct.c_size_t, ct.c_int, u64, u32, ct.POINTER(Image)]
    lib.uwu_encode_c.argtypes = [ct.POINTER(Params), ct.c_char_p, ct.POINTER(ptr), ct.POINTER(ct.c_size_t)]
    return lib


def decoded_hash(lib, blob, flags):
    h = hashlib.sha256()
    frame, count = 0, 1
    while frame < count:
        img = Image(struct_size=ct.sizeof(Image))
        if lib.uwu_decode_any_c(blob, len(blob), frame, 0, flags | JPEG_BYTES, ct.byref(img)) != 0:
            raise RuntimeError(lib.codec_last_error().decode())
        h.update(ct.string_at(img.pixels, img.size))
        lib.codec_free(img.pixels)
        count = 1 if img.flags & IS_JPEG else img.frame_count
        frame += 1
    return h.hexdigest()


def picture(width, height, channels):
    """Photo-like content: slopes, a few hard edges and noise."""
    out, seed = bytearray(), 1
    for y in range(height):
        for x in range(width):
            seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
            noise = (seed >> 16) % 13 - 6
            edge = 60 if (x // 24 + y // 17) % 5 == 0 else 0
            px = [40 + x * 130 // width + edge, 60 + y * 120 // height + edge, 180 - (x + y) * 90 // (width + height)]
            out += bytes(max(0, min(255, v + noise)) for v in px)
            if channels == 4:
                out.append(min(255, x * 400 // width))
    return bytes(out)


def encoded_hashes(lib):
    result = {}
    w, h = 193, 131
    for channels in (3, 4):
        pixels = picture(w, h, channels)
        for name, settings in {
            "lossless": {"lossless": 1}, "lossless-fast": {"lossless": 1, "preset": 1},
            "q12": {"q": 12}, "q12-fast": {"q": 12, "preset": 1}, "q12-realtime": {"q": 12, "preset": 2},
            "q5-tuned": {"q": 5, "tune": 1},
        }.items():
            digests = set()
            for threads in (1, 4):
                p = Params(struct_size=ct.sizeof(Params), width=w, height=h, channels=channels, threads=threads,
                           **settings)
                out, size = ptr(), ct.c_size_t()
                if lib.uwu_encode_c(ct.byref(p), pixels, ct.byref(out), ct.byref(size)) != 0:
                    raise RuntimeError(lib.codec_last_error().decode())
                digests.add(hashlib.sha256(ct.string_at(out, size.value)).hexdigest())
                lib.codec_free(out)
            key = f"{'rgba' if channels == 4 else 'rgb'}-{name}"
            if len(digests) != 1:
                raise RuntimeError(f"{key}: the file depends on the number of threads")
            result[key] = digests.pop()
    return result


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    name = {"win32": "codec_native.dll", "darwin": "codec_native.dylib"}.get(sys.platform, "codec_native.so")
    lib = load(args[0] if args else os.path.join(ROOT, "cpp", name))
    now = {"samples": {}, "encoded": encoded_hashes(lib)}
    for f in sorted(os.listdir(SAMPLES)):
        if f.endswith(".uwu"):
            with open(os.path.join(SAMPLES, f), "rb") as fh:
                blob = fh.read()
            now["samples"][f] = {"rgba8": decoded_hash(lib, blob, AS_8BIT | AS_RGBA), "raw": decoded_hash(lib, blob, 0)}

    if "--update" in sys.argv:
        with open(GOLDEN, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(now, fh, indent=1)
            fh.write("\n")
        print(f"Wrote {GOLDEN}: {len(now['samples'])} samples, {len(now['encoded'])} encoded files")
        return 0

    with open(GOLDEN, encoding="utf-8") as fh:
        want = json.load(fh)
    bad = 0
    for part in ("samples", "encoded"):
        for key in sorted(set(want[part]) | set(now[part])):
            ok = want[part].get(key) == now[part].get(key)
            bad += not ok
            print(f"  [{'PASS' if ok else 'FAIL'}] {part}: {key}")
    print("Same output as the reference platform." if not bad else f"{bad} differences")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
