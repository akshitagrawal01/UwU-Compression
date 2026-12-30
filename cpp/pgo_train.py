"""Train the PGO profile: py -3.12 pgo_train.py <instrumented codec_native dll>

Uses generated images, plus crops from Test/public/div2k_val if that folder exists. None of the images
in the papers' speed tables are used. PGO changes speed only, never the encoded bytes.
"""
import glob, os, sys
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.environ["CODEC_NATIVE_LIB"] = os.path.abspath(sys.argv[1])
sys.path.insert(0, ROOT)
import codec_cpp as C


def photo(h, w, seed):
    r = np.random.default_rng(seed)
    y, x = np.mgrid[0:h, 0:w] / max(h, w)
    base = sum(np.sin(f * x + g * y + p) * 90 / k for k, (f, g, p) in enumerate(r.uniform(2, 60, (12, 3)), 1))
    img = np.stack([128 + base * s for s in (1.0, 0.9, 0.7)], -1) + r.normal(0, 4, (h, w, 1)) + r.normal(0, 2, (h, w, 3))
    return np.clip(img, 0, 255).astype(np.uint8)


def screen(h, w, seed):
    r = np.random.default_rng(seed)
    img = np.full((h, w, 3), 245, np.uint8)
    for _ in range(60):
        y0, x0 = r.integers(0, h), r.integers(0, w)
        img[y0:y0 + r.integers(2, 60), x0:x0 + r.integers(2, 200)] = r.integers(0, 255, 3)
    glyph = r.integers(0, 2, (26, 12, 7)) * 200
    for row in range(20, h - 20, 18):
        for col in range(20, w - 20, 8):
            img[row:row + 12, col:col + 7] -= np.minimum(img[row:row + 12, col:col + 7],
                                                         glyph[r.integers(0, 26)][..., None].astype(np.uint8))
    return img


imgs = [photo(768, 1024, 1), photo(512, 768, 2), screen(768, 1024, 3)]
files = [p for p in sorted(glob.glob(os.path.join(ROOT, "Test", "public", "**", "08[0-9][0-9].png"), recursive=True))]
if files:
    from PIL import Image
    for p in files[60:63]:
        a = np.array(Image.open(p).convert("RGB"))
        imgs.append(np.ascontiguousarray(a[200:968, 200:1224]))

for im in imgs:
    for kw in ({"preset": "realtime"}, {"preset": "fast"}, {}, {"psnr": True}):
        for q in (8, 17):
            C.decode(C.encode(im, q, **kw))
    for preset in ("fast", "default"):
        C.decode(C.encode(im, lossless=True, preset=preset))
        C.decode(C.encode(im[:, :, 1], lossless=True, preset=preset))               # gray
        deep = im.astype(np.uint16) * 64 + np.roll(im, 7, 1) // 4                   # 14 bits
        C.decode(C.encode(deep, lossless=True, bit_depth=14, preset=preset))
try:
    import io
    from PIL import Image
    for im in imgs:
        for q, sub in ((85, 2), (95, 0)):
            jpg = io.BytesIO()
            Image.fromarray(im).save(jpg, "JPEG", quality=q, subsampling=sub)
            if C.unpack_jpeg(C.pack_jpeg(jpg.getvalue())) != jpg.getvalue():
                raise SystemExit("JPEG packing is not exact")
except ImportError:
    print("Pillow not found: no training for JPEG packing.")
print(f"PGO training done on {len(imgs)} images ({len(files[60:63])} from DIV2K).")
