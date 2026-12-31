"""Test suite: round trips, limits, damaged files and sample files.

    py -3.12 test_cpp.py                  # everything
    py -3.12 test_cpp.py --fuzz N         # N damaged inputs per file kind (default 300)
    py -3.12 test_cpp.py --make-samples   # rewrite samples_uwu and its hashes after a format change

Fuzzing runs in child processes, so a crash is caught and reported instead of ending the test run.
"""
import hashlib
import io
import json
import os
import pickle
import random
import struct
import subprocess
import sys
import tempfile
import time
import zlib

import numpy as np
from PIL import Image

ROOT = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, ROOT)
import codec_cpp as C

FAILS = []


def check(cond, msg):
    print(("  [PASS] " if cond else "  [FAIL] ") + msg, flush=True)
    if not cond:
        FAILS.append(msg)


def refused(fn, *args, kind=ValueError, **kw):
    """True when fn raises a clean error."""
    try:
        fn(*args, **kw)
        return False
    except kind:
        return True


def photo(h, w, seed=0):
    r = np.random.default_rng(seed)
    y, x = np.mgrid[0:h, 0:w] / max(h, w)
    base = np.stack([np.sin(6 * x + c) * 60 + np.cos(5 * y - c) * 50 + 128 for c in (0, 1, 2)], -1)
    return np.clip(base + r.normal(0, 6, base.shape), 0, 255).astype(np.uint8)


def screen(h, w, seed=1):
    r = np.random.default_rng(seed)
    img = np.full((h, w, 3), 245, np.uint8)
    for _ in range(12):
        y0, x0 = r.integers(0, h), r.integers(0, w)
        img[y0:y0 + r.integers(2, 40), x0:x0 + r.integers(2, 80)] = r.integers(0, 255, 3)
    return img


def deep(h, w, nc, depth, seed=5):
    """Smooth image with noise in the low bits, uint16."""
    r = np.random.default_rng(seed)
    y, x = np.mgrid[0:h, 0:w] / max(h, w)
    m = (1 << depth) - 1
    a = np.stack([(np.sin(5 * x + c) * np.cos(4 * y + c) * 0.45 + 0.5) * m for c in range(nc)], -1)
    return np.clip(a + r.normal(0, m / 500, a.shape), 0, m).astype(np.uint16)


def jpeg(img, **kw):
    buf = io.BytesIO()
    Image.fromarray(img).save(buf, "JPEG", **kw)
    return buf.getvalue()


def animation(n=6, h=60, w=90, alpha=False):
    base = screen(h, w)
    out = []
    for i in range(n):
        f = base.copy()
        f[10:30, 5 + 8 * i:25 + 8 * i] = (200, 40, 10 * i)
        if alpha:
            a = np.full((h, w, 1), 255, np.uint8)
            a[:, :i * 5] = 40 * i
            f = np.concatenate([f, a], 2)
        out.append(f)
    out.insert(3, out[2].copy())  # a repeated frame
    return out


def psnr(a, b):
    m = np.mean((a.astype(float) - b.astype(float)) ** 2)
    return 99.0 if m == 0 else 10 * np.log10(255 ** 2 / m)


SIZES = [(1, 1), (3, 5), (17, 33), (65, 129), (200, 301)]


def lossy():
    print("== Lossy round trips (verify = the decoder gives exactly the encoder's image)")
    for (h, w) in SIZES + [(64, 64)]:
        for name, img in (("photo", photo(h, w)), ("screen", screen(h, w))):
            for kw in ({}, {"preset": "fast"}, {"preset": "realtime"}, {"psnr": True, "threads": 2}):
                b = C.encode(img, 12, verify=True, **kw)
                d = C.decode(b)
                check(d.shape == img.shape and psnr(img, d) > (27 if h > 9 else 15), f"{name} {h}x{w} {kw}: {len(b)} B, {psnr(img, d):.1f} dB")


def lossless():
    print("== Lossless round trips, 8 bits")
    r = np.random.default_rng(3)
    for (h, w) in SIZES:
        noise = r.integers(0, 256, (h, w, 3), dtype=np.uint8)
        for name, img in (("photo", photo(h, w)), ("screen", screen(h, w)), ("noise", noise)):
            for preset in ("default", "fast"):
                ok, sizes = True, []
                for a in (img, img[:, :, 0], img[:, :, :2], np.dstack([img, img[:, :, 1]])):  # RGB, L, LA, RGBA
                    b = C.encode(a, lossless=True, preset=preset)
                    sizes.append(len(b))
                    ok &= np.array_equal(C.decode(b), a) and C.info(b)["channels"] == (a.shape[2] if a.ndim == 3 else 1)
                check(ok, f"{name} {h}x{w} {preset}: RGB, L, LA, RGBA exact {sizes}")

    print("== Lossless round trips, 9 to 16 bits")
    for (h, w) in SIZES:
        for nc in (1, 2, 3, 4):
            ok = True
            for depth in (9, 10, 12, 14, 16):
                a = deep(h, w, nc, depth)
                a = a[:, :, 0] if nc == 1 else a
                for preset in ("default", "fast"):
                    b = C.encode(a, lossless=True, bit_depth=depth, preset=preset)
                    ok &= np.array_equal(C.decode(b), a) and C.info(b)["bit_depth"] == depth
            check(ok, f"{nc} channel(s) {h}x{w}: exact")
    noise = r.integers(0, 65536, (70, 90, 3), dtype=np.uint16)
    b = C.encode(noise, lossless=True)
    check(np.array_equal(C.decode(b), noise) and len(b) < noise.nbytes * 1.05, f"16-bit noise: {noise.nbytes} -> {len(b)} B")
    edge = np.zeros((40, 50, 3), np.uint16)
    edge[::2] = 65535
    b = C.encode(edge, lossless=True)
    check(np.array_equal(C.decode(b), edge) and len(b) < 500, f"16-bit black/white rows: {len(b)} B")
    padded = photo(200, 301).astype(np.uint16) * 257
    a, b = len(C.encode(padded, lossless=True)), len(C.encode(photo(200, 301), lossless=True))
    check(a < b * 1.15, f"8-bit data stretched to 16 bits costs {a} B, as 8-bit image {b} B")
    big = deep(1100, 1000, 1, 12)[:, :, 0]
    b = C.encode(big, lossless=True, bit_depth=12, threads=4)
    check(b == C.encode(big, lossless=True, bit_depth=12, threads=1) and np.array_equal(C.decode(b), big), "striped image: same bytes with 1 and 4 threads")
    check(refused(C.encode, deep(9, 9, 3, 12)) and refused(C.encode, deep(9, 9, 3, 12), lossless=True, bit_depth=10),
          "lossy above 8 bits and samples above bit_depth are refused")


def alpha():
    print("== Alpha")
    h, w = 97, 131
    y, x = np.mgrid[0:h, 0:w]
    planes = {"gradient": (x * 255 // (w - 1)).astype(np.uint8), "opaque": np.full((h, w), 255, np.uint8),
              "cutout": np.where((x - w // 2) ** 2 + (y - h // 2) ** 2 < 900, 255, 0).astype(np.uint8)}
    for name, a in planes.items():
        rgba = np.dstack([photo(h, w, 11), a])
        d = C.decode(C.encode(rgba, 12, verify=True))
        check(np.array_equal(d[:, :, 3], a) and psnr(rgba[:, :, :3], d[:, :, :3]) > 27, f"{name}: exact in a lossy image")
    plain, solid = len(C.encode(rgba[:, :, :3])), len(C.encode(np.dstack([rgba[:, :, :3], planes["opaque"]])))
    check(plain == solid, "opaque alpha costs nothing")


def layouts():
    print("== decode() conversions")
    im = np.dstack([photo(40, 50), screen(40, 50)[:, :, 0]])
    b = C.encode(im, lossless=True)
    check(np.array_equal(C.decode(b, mode="RGB"), im[:, :, :3]), "RGBA -> RGB")
    g = im[:, :, 0]
    d = C.decode(C.encode(g, lossless=True), mode="RGBA")
    check(np.array_equal(d, np.dstack([g, g, g, np.full_like(g, 255)])), "gray -> RGBA")
    a = deep(40, 50, 3, 10)
    d = C.decode(C.encode(a, lossless=True, bit_depth=10), eight_bit=True)
    check(d.dtype == np.uint8 and np.array_equal(d, (a.astype(np.uint32) * 255 + 511) // 1023), "10 bits -> 8 bits")


def metadata():
    print("== Metadata")
    exif = b"MM\0*\0\0\0\x08\0\x01\x01\x12\0\x03\0\0\0\x01\0\x06\0\0\0\0\0\0"
    primaries = ((0.708, 0.292), (0.17, 0.797), (0.131, 0.046), (0.3127, 0.329), 1000, 0.005)
    b = C.encode(deep(20, 30, 3, 10), lossless=True, bit_depth=10, icc=b"icc" * 99, exif=exif, xmp=b"<x/>",
                 cicp=(9, 16, 0, 1), mdcv=primaries, clli=(1000, 400))
    i = C.info(b)
    check(i["cicp"] == (9, 16, 0, 1) and i["orientation"] == 6 and i["has_icc"] and i["has_exif"] and i["has_xmp"], "flags, cicp, orientation")
    check(C.get_chunk(b, "iccp") == b"icc" * 99 and C.get_chunk(b, "exif") == exif and C.get_chunk(b, "xmp ") == b"<x/>"
          and C.get_chunk(b, "prev") is None, "icc, exif and xmp bytes")
    check(struct.unpack("<8H2I", C.get_chunk(b, "mdcv")) == (35400, 14600, 8500, 39850, 6550, 2300, 15635, 16450, 10000000, 50)
          and struct.unpack("<2I", C.get_chunk(b, "clli")) == (10000000, 4000000), "mastering display and light level")
    j = jpeg(photo(30, 40), exif=b"Exif\0\0" + exif, icc_profile=b"profile")
    check(C.jpeg_metadata(j) == {"icc": b"profile", "exif": exif}, "metadata of a JPEG file")


def tiles():
    print("== Tiles and regions")
    r = np.random.default_rng(8)
    for name, a, kw in (("RGB lossless", photo(300, 401), {"lossless": True}), ("RGBA lossy", np.dstack([photo(300, 401)] * 2)[:, :, :4], {}),
                        ("gray 12-bit", deep(300, 401, 1, 12)[:, :, 0], {"lossless": True, "bit_depth": 12}),
                        ("untiled", photo(300, 401), {"tile": 0})):
        b = C.encode(a, **{"tile": 128, "verify": True, **kw})
        d = C.decode(b)
        ok = d.shape == a.shape and (np.array_equal(d, a) if "lossless" in kw else psnr(a, d) > 25)
        for _ in range(12):
            x, y = int(r.integers(0, 401)), int(r.integers(0, 300))
            w, h = int(r.integers(1, 402 - x)), int(r.integers(1, 301 - y))
            ok &= np.array_equal(C.decode_region(b, x, y, w, h), d[y:y + h, x:x + w])
        check(ok, f"{name}: full image and 12 regions")
    check(all(refused(C.decode_region, b, *q) for q in ((-1, 0, 5, 5), (0, 0, 402, 5), (400, 0, 2, 1), (0, 0, 0, 1), (2**31 - 1, 0, 2**31 - 1, 1))),
          "regions outside the image are refused")
    a = photo(300, 401)
    check(C.encode(a, tile=128, threads=1) == C.encode(a, tile=128, threads=4), "same bytes with 1 and 4 threads")


def animations():
    print("== Animation")
    for name, seq in (("RGB", animation()), ("RGBA", animation(alpha=True)), ("gray", [f[:, :, 0] for f in animation()])):
        dur = [10 * (i + 1) for i in range(len(seq))]
        b = C.encode_animation(seq, dur, loop=3, lossless=True, verify=True)
        got = list(C.frames(b))
        i = C.info(b)
        check(len(got) == len(seq) and all(np.array_equal(f, g) and d == e for (g, e), f, d in zip(got, seq, dur))
              and i["loop_count"] == 3 and i["frame_count"] == len(seq), f"{name} lossless: exact, {len(b)} B for {len(seq)} frames")
        check(all(np.array_equal(C.decode(b, k), seq[k]) for k in (4, 0, len(seq) - 1)), f"{name}: any frame by number")
        lo = C.encode_animation(seq, 40, q=8)
        check(all(psnr(f, g) > 28 for f, (g, _) in zip(seq, C.frames(lo))), f"{name} lossy: {len(lo)} B")
    check(refused(C.decode, b, len(seq)) and refused(C.decode, b, -1), "frame number out of range is refused")
    buf = io.BytesIO()
    ims = [Image.fromarray(f) for f in animation()]
    ims[0].save(buf, "GIF", save_all=True, append_images=ims[1:], duration=80, loop=0)
    fr, dur, loop = C.read_animation(io.BytesIO(buf.getvalue()))
    b = C.encode_animation(fr, dur, loop, lossless=True)
    check(all(np.array_equal(f, g) for f, (g, _) in zip(fr, C.frames(b))) and sum(d for _, d in C.frames(b)) == sum(dur), "GIF through Pillow")
    check(len(list(C.frames(C.encode(photo(9, 9))))) == 1, "a still image plays as one frame")


def previews():
    print("== Preview")
    img = photo(300, 401)
    for kw in ({}, {"lossless": True}, {"tile": 128}):
        b = C.encode(img, preview=64, **kw)
        n = next(k for k in range(0, len(b), 16) if not refused(C.decode_preview, b[:k]))
        p = C.decode_preview(b[:n])
        small = np.array(Image.fromarray(img).resize((64, 48), Image.BOX))
        check(p.shape == (48, 64, 3) and psnr(p, small) > 25 and refused(C.decode_preview, b[:n - 32], kind=C.NeedMoreData),
              f"{kw}: complete after {n} of {len(b)} B")
    check(refused(C.decode_preview, C.encode(img)), "a file without a preview says so")


def packed_jpeg():
    print("== Packed JPEG files")
    img = photo(97, 131)
    for name, kw in (("q30", {"quality": 30}), ("q95 4:4:4", {"quality": 95, "subsampling": 0}), ("progressive", {"progressive": True})):
        j = jpeg(img, **kw)
        b = C.pack_jpeg(j)
        i = C.info(b)
        ref = np.array(Image.open(io.BytesIO(j)).convert("RGB"))
        check(C.unpack_jpeg(b) == j and (i["width"], i["height"], i["payload"]) == (131, 97, "jpeg"), f"{name}: byte-exact, {len(j)} -> {len(b)} B")
        check(psnr(C.decode(b), ref) > 35, f"{name}: decode() gives its pixels")
    j = jpeg(img[:, :, 0])
    check(C.decode(C.pack_jpeg(j)).shape == (97, 131), "gray JPEG")
    check(refused(C.pack_jpeg, b"not a jpeg") and refused(C.unpack_jpeg, C.encode(img)), "wrong input is refused")


def limits():
    print("== Limits and wrong input")
    img = photo(256, 256)
    for name, b in (("lossy", C.encode(img)), ("lossless", C.encode(img, lossless=True)), ("jpeg", C.pack_jpeg(jpeg(img)))):
        check(refused(C.decode, b, max_pixels=256 * 256 - 1) and C.decode(b, max_pixels=256 * 256).shape == img.shape, f"{name}: max_pixels")
    flat = C.encode(np.zeros((5000, 5000), np.uint8), lossless=True)
    check(refused(C.decode, flat, untrusted=True) and C.decode(flat).shape == (5000, 5000), f"25 MP in {len(flat)} B: refused only when untrusted")
    b = C.encode(img)
    check(refused(C.decode, b"") and refused(C.decode, b"UWU1") and refused(C.decode, b[24:]) and refused(C.decode, b"\x89PNG" + b[4:]),
          "empty, short, bare payload and foreign files")
    check(repair(b) == b, "checksums are as described in the specification")
    check(refused(C.decode, b + chunk(b[:16], b"XTRA", b"abc")), "an unknown required chunk is refused")
    check(np.array_equal(C.decode(b + chunk(b[:16], b"xtra", b"abc")), C.decode(b)), "an unknown optional chunk is skipped")
    check(refused(C.decode, b + b[16:]) and refused(C.decode, b + b"\0"), "repeated chunks and trailing bytes are refused")
    small = photo(40, 56)
    for name, b in (("lossy", C.encode(small, exif=b"II*\0\x08\0\0\0\0\0\0\0\0\0")), ("lossless", C.encode(small, lossless=True)),
                    ("tiles", C.encode(photo(128, 128), tile=64)), ("animation", C.encode_animation([small, small[::-1]], 40)), ("jpeg", C.pack_jpeg(jpeg(small)))):
        missed = 0
        for i in range(len(b)):
            bad = bytearray(b)
            bad[i] ^= 1 << (i * 5 & 7)
            missed += not refused(C.unpack_jpeg if name == "jpeg" else C.decode, bytes(bad))
        check(missed == 0, f"{name}: one wrong bit in any of {len(b)} bytes is noticed")
    check(all(refused(C.encode, *a, **k) for a, k in (((img.astype(float),), {}), ((img[:0],), {}), ((img,), {"q": -1}),
          ((img,), {"q": float("nan")}), ((img,), {"tile": 100}), ((img,), {"preview": 5000}), ((img,), {"advanced": "nope=1"}))),
          "bad encoder arguments")


def read_png(blob):
    """Strict PNG reader: checks every checksum. Pillow cuts 16-bit colour to 8 bits."""
    assert blob[:8] == b"\x89PNG\r\n\x1a\n"
    at, idat = 8, b""
    while at < len(blob):
        n, name = struct.unpack(">I4s", blob[at:at + 8])
        data = blob[at + 8:at + 8 + n]
        assert zlib.crc32(name + data) == struct.unpack(">I", blob[at + 8 + n:at + 12 + n])[0]
        if name == b"IHDR":
            w, h, depth, kind = struct.unpack(">IIBB", data[:10])
        idat += data if name == b"IDAT" else b""
        at += 12 + n
    assert name == b"IEND"
    z = zlib.decompressobj()
    raw = z.decompress(idat)
    nc = {0: 1, 4: 2, 2: 3, 6: 4}[kind]
    bpp = nc * depth // 8
    assert z.eof and not z.unused_data and len(raw) == h * (w * bpp + 1)
    rows = np.frombuffer(raw, np.uint8).reshape(h, -1)
    out = np.zeros((h + 1, w + 1, bpp), np.int32)
    for y in range(h):
        line, up, cur = rows[y, 1:].reshape(w, bpp).astype(np.int32), out[y], out[y + 1]
        f = rows[y, 0]
        if f == 0:
            cur[1:] = line
        elif f == 1:
            cur[1:] = np.cumsum(line, 0) & 255
        elif f == 2:
            cur[1:] = (line + up[1:]) & 255
        else:
            for x in range(w):
                a, b, c = cur[x], up[x + 1], up[x]
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                cur[x + 1] = (line[x] + ((a + b) // 2 if f == 3 else np.where((pa <= pb) & (pa <= pc), a, np.where(pb <= pc, b, c)))) & 255
    px = out[1:, 1:].astype(np.uint8)
    return px.reshape(h, w, nc) if depth == 8 else px.copy().view(">u2").astype(np.uint16).reshape(h, w, nc)


def png_output():
    exe = os.path.join(ROOT, "cpp", "codec_cli.exe" if os.name == "nt" else "codec_cli")
    if not os.path.isfile(exe):
        return
    print("== PNG output")
    p, s = photo(150, 200), screen(150, 200)
    noise = np.random.default_rng(3).integers(0, 256, (150, 200, 3), np.uint8)
    d = deep(60, 50, 4, 16)
    cases = {"gray": p[:, :, :1], "gray + alpha": s[:, :, :2], "colour": p, "colour + alpha": np.dstack([s, p[:, :, 0]]),
             "16-bit gray": d[:, :, :1], "16-bit colour": d[:, :, :3], "16-bit colour + alpha": d, "one pixel": p[:1, :1],
             "one row": p[:1], "one column": p[:, :1], "flat": np.full((150, 200, 3), 7, np.uint8), "noise": noise}
    with tempfile.TemporaryDirectory(prefix="uwu_png_") as tmp:
        src, dst = os.path.join(tmp, "a.uwu"), os.path.join(tmp, "a.png")

        def convert(img):
            with open(src, "wb") as f:
                f.write(C.encode(img, lossless=True))
            subprocess.run([exe, "decode", src, dst], check=True, capture_output=True)
            with open(dst, "rb") as f:
                return f.read()

        bad = [k for k, img in cases.items() if not np.array_equal(read_png(convert(img)), img)]
        check(not bad, f"exact pixels for {len(cases)} kinds of picture {bad or ''}")
        # several strips, with photo, text, noise and flat parts
        big = np.vstack([np.tile(x, (4, 5, 1)) for x in (p, s, noise, cases["flat"], p)])
        blob = convert(big)
        with Image.open(dst) as im:
            check(np.array_equal(np.array(im), big) and blob.count(b"IDAT") > 4, "a large picture in several strips")
        Image.fromarray(big).save(dst, compress_level=6)
        check(len(blob) < 1.05 * os.path.getsize(dst), f"size {len(blob)}, Pillow {os.path.getsize(dst)}")


def cli():
    exe = os.path.join(ROOT, "cpp", "codec_cli.exe" if os.name == "nt" else "codec_cli")
    if not os.path.isfile(exe):
        return
    print("== Command line tool")
    a = photo(60, 80)
    with tempfile.TemporaryDirectory(prefix="uwu_cli_") as tmp:
        # letters from several alphabets: no single Windows code page has them all
        base = os.path.join(tmp, "\u5199\u771f \u0444\u043e\u0442\u043e \u00e9\u0142 \U0001f431")
        run = lambda *x: subprocess.run([exe, *map(str, x)], capture_output=True).returncode
        Image.fromarray(a).save(base + ".png")
        ok = run("encode", base + ".png", base + ".uwu", "--lossless") == 0 and run("info", base + ".uwu") == 0
        for ext in ("png", "bmp", "tga", "ppm"):
            ok = ok and run("decode", base + ".uwu", base + "2." + ext) == 0
            ok = ok and np.array_equal(np.array(Image.open(base + "2." + ext)), a)
        ok = ok and run("decode", base + ".uwu", base + "2.jpg") == 0 and os.path.getsize(base + "2.jpg") > 0
        check(ok, "Unicode file names: encode, info and decode to png, bmp, tga, ppm, jpg")
        d = deep(40, 50, 3, 10)
        with open(base + ".ppm", "wb") as f:
            f.write(b"P6\n50 40\n1023\n" + d.astype(">u2").tobytes())
        ok = run("encode", base + ".ppm", base + ".uwu", "--lossless", "--cicp", "9/16/0/1") == 0
        ok = ok and run("decode", base + ".uwu", base + "3.ppm") == 0 and run("decode", base + ".uwu", base + "3.png") == 0
        with open(base + "3.png", "rb") as f:
            png = f.read()
        check(ok and open(base + "3.ppm", "rb").read() == open(base + ".ppm", "rb").read() and b"cICP\x09\x10\x00\x01" in png,
              "10-bit PPM round trip, cICP in the PNG output")
        ok = run("anim", base + ".uwu", base + ".png", base + "2.png", "--delay", 40) == 0 and run("encode", base + ".png") == 1
        with open(base + ".uwu", "rb") as f:
            check(ok and C.info(f.read())["frame_count"] == 2, "anim, and an error exit code for missing arguments")


STACK_CHILD = r'''
import sys, ctypes
sys.path.insert(0, ".")
import test_cpp as T, numpy as np
C, ok = T.C, []
def work(_):
    a, d = T.photo(192, 256), T.deep(192, 256, 4, 16)
    ok.append(C.decode(C.encode(a, preview=64, tile=128)).shape == a.shape
              and np.array_equal(C.decode(C.encode(a, lossless=True)), a) and np.array_equal(C.decode(C.encode(d, lossless=True)), d)
              and C.decode(C.pack_jpeg(T.jpeg(a))).shape == a.shape and len(list(C.frames(C.encode_animation(T.animation())))) == 7)
    return 0
k32 = ctypes.WinDLL("kernel32")
k32.CreateThread.restype = ctypes.c_void_p
k32.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
cb = ctypes.WINFUNCTYPE(ctypes.c_uint32, ctypes.c_void_p)(work)
# 0x10000 = STACK_SIZE_PARAM_IS_A_RESERVATION: without it Windows keeps the larger default stack
h = k32.CreateThread(None, ctypes.c_size_t(1 << 20), cb, None, 0x10000, None)
k32.WaitForSingleObject(h, 0xFFFFFFFF)
sys.exit(0 if ok == [True] else 1)
'''


def small_stack():
    if os.name != "nt":
        return
    print("== 1 MB thread stack (the Windows default)")
    r = subprocess.run([sys.executable, "-c", STACK_CHILD], cwd=ROOT, capture_output=True, timeout=300)
    check(r.returncode == 0, f"every file kind on a 1 MB stack (exit code {r.returncode})")


def seeds():
    """One small file of every kind."""
    img = photo(48, 72)
    rgba = np.dstack([screen(48, 72), img[:, :, 0]])
    return {
        "lossy": C.encode(img),
        "lossy-psnr": C.encode(img, psnr=True),
        "lossless-photo": C.encode(img, lossless=True),
        "lossless-screen": C.encode(screen(48, 72), lossless=True),
        "gray-alpha": C.encode(rgba[:, :, 2:], lossless=True),
        "rgba-preview-meta": C.encode(rgba, preview=32, icc=b"i" * 40, exif=b"II*\0\x08\0\0\0\0\0\0\0\0\0", cicp=(1, 13, 0, 1)),
        "deep": C.encode(deep(48, 72, 3, 16), lossless=True),
        "deep-mapped": C.encode(img.astype(np.uint16) * 257, lossless=True, preset="fast"),
        "tiled": C.encode(photo(100, 140), lossless=True, tile=64),
        "animation": C.encode_animation(animation(alpha=True), lossless=True),
        "jpeg": C.pack_jpeg(jpeg(img, quality=80)),
        "jpeg-progressive": C.pack_jpeg(jpeg(img, progressive=True)),
    }


FUZZ_CHILD = r'''
import sys, os, pickle, itertools
sys.path.insert(0, os.getcwd())
import codec_cpp as C
inputs = pickle.load(open(sys.argv[1], "rb"))
with open(sys.argv[2], "w") as log:
    for i in range(int(sys.argv[3]), len(inputs)):
        log.seek(0); log.write("%8d" % i); log.flush()
        b = inputs[i]
        for f in (lambda: C.decode(b, max_pixels=1 << 20), lambda: C.info(b), lambda: C.decode_region(b, 3, 5, 30, 20, max_pixels=1 << 20),
                  lambda: C.decode_preview(b), lambda: list(itertools.islice(C.frames(b, max_pixels=1 << 20, untrusted=True), 20)),
                  lambda: C.get_chunk(b, "iccp"), lambda: C.unpack_jpeg(b)):
            try:
                f()
            except (ValueError, MemoryError):
                pass
'''


def chunk(head, name, data):
    """A container chunk with its checksum; head: the first 16 bytes of the file."""
    start = name + struct.pack("<I", len(data))
    return start + struct.pack("<I", zlib.crc32(head + start + data)) + data


def repair(b):
    """The file with checksums that fit."""
    b, pos = bytearray(b), 16
    while pos + 12 <= len(b):
        n = min(int.from_bytes(b[pos + 4:pos + 8], "little"), len(b) - pos - 12)
        b[pos + 8:pos + 12] = struct.pack("<I", zlib.crc32(bytes(b[:16] + b[pos:pos + 8] + b[pos + 12:pos + 12 + n])))
        pos += 12 + n
    return bytes(b)


def damage(rnd, good, k):
    b = bytearray(good)
    if k == 0:
        return bytes(b[:rnd.randrange(len(b))])                     # truncate
    if k == 1:
        for _ in range(rnd.randint(1, 4)):                          # bytes anywhere
            b[rnd.randrange(len(b))] = rnd.randrange(256)
    elif k == 2:
        for _ in range(rnd.randint(1, 3)):                          # headers
            b[rnd.randrange(min(len(b), 80))] = rnd.choice((0, 1, 2, 127, 255, rnd.randrange(256)))
    elif k == 3:
        b += bytes(rnd.randrange(256) for _ in range(rnd.randint(1, 64)))
    else:                                                           # cut out or repeat a piece
        i, n = rnd.randrange(len(b)), rnd.randint(1, 40)
        b = b[:i] + b[i + n:] if rnd.random() < 0.5 else b[:i + n] + b[i:]
    # Mostly with checksums that fit again, or the damage would never reach the decoders.
    return bytes(b) if rnd.random() < 0.1 else repair(b)


def fuzz(n):
    print(f"== Damaged files ({n} per kind)")
    rnd = random.Random(1234)
    with tempfile.TemporaryDirectory(prefix="uwu_fuzz_") as tmp:
        child, data, log = (os.path.join(tmp, x) for x in ("child.py", "in.pkl", "log.txt"))
        with open(child, "w") as f:
            f.write(FUZZ_CHILD)
        for kind, good in seeds().items():
            inputs = [damage(rnd, good, rnd.randrange(5)) for _ in range(n)]
            with open(data, "wb") as f:
                pickle.dump(inputs, f)
            bad, start = [], 0
            while start < n and len(bad) < 10:
                open(log, "w").close()
                try:
                    rc = subprocess.run([sys.executable, child, data, log, str(start)], cwd=ROOT, capture_output=True, timeout=60 + n).returncode
                except subprocess.TimeoutExpired:
                    rc = "hang"
                if rc == 0:
                    break
                with open(log) as f:
                    i = int(f.read() or start)
                bad.append((i, rc))
                keep = os.path.join(tempfile.gettempdir(), f"uwu_crash_{kind}_{i}.bin")
                with open(keep, "wb") as f:
                    f.write(inputs[i])
                start = i + 1
            check(not bad, f"{kind}: {n} inputs, {len(bad)} crashes or hangs" + (f" {bad[:3]}" if bad else ""))


SAMPLES = os.path.join(ROOT, "samples_uwu")


def pixel_hash(blob):
    h = hashlib.sha256()
    for a, ms in C.frames(blob):
        h.update(repr((a.shape, str(a.dtype), ms)).encode() + a.tobytes())
    return h.hexdigest()[:32]


def make_samples():
    p, s = photo(240, 320), screen(240, 320)
    files = {
        "lossy": C.encode(p), "lossy_psnr_tiled": C.encode(p, psnr=True, tile=128),
        "lossless_photo": C.encode(p, lossless=True), "lossless_screen": C.encode(s, lossless=True),
        "gray": C.encode(p[:, :, 1], lossless=True), "rgba_preview": C.encode(np.dstack([p, s[:, :, 0]]), preview=64),
        "deep_10bit_pq": C.encode(deep(240, 320, 3, 10), lossless=True, bit_depth=10, cicp=(9, 16, 0, 1)),
        "animation": C.encode_animation(animation(), 80, lossless=True),
        "jpeg": C.pack_jpeg(jpeg(p)), "jpeg_progressive": C.pack_jpeg(jpeg(p, progressive=True)),
    }
    os.makedirs(SAMPLES, exist_ok=True)
    for name, b in files.items():
        with open(os.path.join(SAMPLES, name + ".uwu"), "wb") as f:
            f.write(b)
    with open(os.path.join(SAMPLES, "golden.json"), "w", newline="\n") as f:
        json.dump({name + ".uwu": pixel_hash(b) for name, b in files.items()}, f, indent=1)
        f.write("\n")
    print(f"wrote {len(files)} samples")


def golden():
    print("== Sample files decode to the recorded pixels")
    with open(os.path.join(SAMPLES, "golden.json")) as f:
        want = json.load(f)
    for name, h in want.items():
        with open(os.path.join(SAMPLES, name), "rb") as f:
            check(pixel_hash(f.read()) == h, name)


if __name__ == "__main__":
    if "--make-samples" in sys.argv:
        make_samples()
        sys.exit(0)
    count = int(sys.argv[sys.argv.index("--fuzz") + 1]) if "--fuzz" in sys.argv else 300
    t = time.time()
    for test in (lossy, lossless, alpha, layouts, metadata, tiles, animations, previews, packed_jpeg, limits, golden, cli, png_output, small_stack):
        test()
    fuzz(count)
    print(f"\n{'ALL PASSED' if not FAILS else f'{len(FAILS)} FAILED'} in {time.time() - t:.0f}s")
    sys.exit(1 if FAILS else 0)
