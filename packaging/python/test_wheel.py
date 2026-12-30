"""Tests the installed package: python packaging/python/test_wheel.py (needs Pillow)."""
import io
import os
import sys

# Test the installed package, not files next to this script.
sys.path = [p for p in sys.path if p and os.path.abspath(p) != os.path.dirname(os.path.abspath(__file__))]

import numpy as np
from PIL import Image, ImageCms, UnidentifiedImageError

import uwu_codec
import uwu_codec.pillow_plugin  # noqa: F401

print("uwu_codec", uwu_codec.version(), uwu_codec.codec_cpp._DLL_PATH)
y, x = np.mgrid[0:90, 0:130]
rgba = np.stack([x * 2 % 256, y * 2, (x ^ y) % 256, np.minimum(255, x * 3)], -1).astype(np.uint8)


def through(im, **options):
    buf = io.BytesIO()
    im.save(buf, "UWU", **options)
    buf.seek(0)
    out = Image.open(buf)
    assert out.format == "UWU" and out.size == im.size
    return out


for mode in ("L", "LA", "RGB", "RGBA"):
    im = Image.fromarray(rgba).convert(mode)
    back = through(im, lossless=True)
    assert back.mode == mode and back.tobytes() == im.tobytes(), mode
im = Image.fromarray((x * 400 + y).astype(np.uint16))
back = through(im, lossless=True)
assert back.mode == "I;16" and np.array_equal(np.asarray(back), np.asarray(im))

back = np.asarray(through(Image.fromarray(rgba), q=5))
assert np.array_equal(back[:, :, 3], rgba[:, :, 3])
assert through(Image.fromarray(rgba[:, :, :3]).convert("P")).mode == "RGB"
assert through(Image.fromarray(rgba[:, :, 0] > 90)).mode == "L"
assert through(Image.fromarray(rgba[:, :, :3]).convert("CMYK")).mode == "RGB"

icc = ImageCms.ImageCmsProfile(ImageCms.createProfile("sRGB")).tobytes()
exif = Image.Exif()
exif[0x0112] = 6
back = through(Image.fromarray(rgba), icc_profile=icc, exif=exif)
assert back.info["icc_profile"] == icc and back.getexif()[0x0112] == 6

pictures = [Image.fromarray(np.roll(rgba, k * 9, 1)) for k in range(4)]
anim = through(pictures[0], save_all=True, append_images=pictures[1:], duration=[50, 60, 70, 80], loop=3, lossless=True)
assert anim.n_frames == 4 and anim.info["loop"] == 3
for k in (0, 1, 3, 2, 0):
    anim.seek(k)
    assert np.array_equal(np.asarray(anim), np.asarray(pictures[k])), k
    assert anim.info["duration"] == 50 + 10 * k

buf = io.BytesIO()
Image.fromarray(rgba[:, :, :3]).save(buf, "JPEG", quality=85)
packed = uwu_codec.pack_jpeg(buf.getvalue())
assert uwu_codec.unpack_jpeg(packed) == buf.getvalue()
assert Image.open(io.BytesIO(packed)).convert("RGB").size == (130, 90)

good = uwu_codec.encode(rgba, lossless=True)
for bad in (good[:30], good[: len(good) // 2], b"UWU1" + bytes(60)):
    try:
        Image.open(io.BytesIO(bad)).load()
        raise AssertionError("damaged file was accepted")
    except (UnidentifiedImageError, OSError):
        pass
try:
    through(pictures[0], quality=80)
    raise AssertionError("quality was accepted")
except ValueError:
    pass
print("All passed")
