"""Tests the gdk-pixbuf loader and the thumbnailer without installing them. Needs Pillow.

    cmake --build build --target pixbufloader-uwu uwu-thumbnailer test_loader
    python integrations/linux/test_desktop.py build/linux_desktop
"""
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
build = os.path.abspath(sys.argv[1])
exe = ".exe" if os.name == "nt" else ""
loader = glob.glob(os.path.join(build, "libpixbufloader-uwu.*[!a]"))[0]
fails = 0


def check(ok, text):
    global fails
    fails += not ok
    print(f"  [{'PASS' if ok else 'FAIL'}] {text}")


def run(*args, **kw):
    return subprocess.run(args, capture_output=True, text=True, timeout=300, **kw)


with open(os.path.join(ROOT, "packaging", "golden.json"), encoding="utf-8") as fh:
    golden = json.load(fh)["samples"]

with tempfile.TemporaryDirectory() as tmp:
    query = run("pkg-config", "--variable=gdk_pixbuf_query_loaders", "gdk-pixbuf-2.0").stdout.strip()
    cache = run(query or "gdk-pixbuf-query-loaders", loader).stdout
    check("image/x-uwu" in cache, "gdk-pixbuf accepts the loader")
    with open(os.path.join(tmp, "loaders.cache"), "w", encoding="utf-8") as fh:
        fh.write(cache)
    env = dict(os.environ, GDK_PIXBUF_MODULE_FILE=os.path.join(tmp, "loaders.cache"))
    # On Linux gdk-pixbuf asks the MIME database for the type of a file, so .uwu must be registered there.
    if os.name != "nt":
        mime = os.path.join(tmp, "share", "mime")
        os.makedirs(os.path.join(mime, "packages"))
        shutil.copy(os.path.join(ROOT, "integrations", "linux", "uwu-mime.xml"),
                    os.path.join(mime, "packages", "uwu.xml"))
        r = run("update-mime-database", mime)
        check(r.returncode == 0, f"MIME type registered {r.stderr.strip()}")
        env["XDG_DATA_HOME"] = os.path.join(tmp, "share")

    for name, want in golden.items():
        path = os.path.join(ROOT, "samples_uwu", name)
        line = run(os.path.join(build, "test_loader" + exe), path, env=env).stdout.splitlines()
        fields = line[0].split() if len(line) == 1 else ["error"]
        ok = fields[0] != "error"
        # Not comparable: packed JPEG (the hash is of the .jpg file) and animations (it covers all frames).
        with open(path, "rb") as fh:
            kind = fh.read(5)[4]
        if ok and kind in (0, 1):
            ok = fields[3] == want["rgba8"]
        check(ok, f"loader: {name}: {' '.join(line)[:200]}")
        out = os.path.join(tmp, "t.png")
        r = run(os.path.join(build, "uwu-thumbnailer" + exe), path, out, "128")
        if r.returncode == 0:
            with Image.open(out) as im:
                im.load()
                check(im.mode == "RGBA" and max(im.size) <= 128, f"thumbnail: {name}: {im.size}")
            os.remove(out)
        else:
            check(False, f"thumbnail: {name}: {r.stderr.strip()}")

    # Damaged files must give an error, not a crash.
    crashes = 0
    for name in golden:
        with open(os.path.join(ROOT, "samples_uwu", name), "rb") as fh:
            blob = fh.read()
        for k in range(8):
            bad = os.path.join(tmp, "bad.uwu")
            data = bytearray(blob[: len(blob) * (k + 1) // 9])
            if k % 2 and len(data) > 40:
                data[17 + k] ^= 0x55
            with open(bad, "wb") as fh:
                fh.write(data)
            a = run(os.path.join(build, "test_loader" + exe), bad, env=env)
            b = run(os.path.join(build, "uwu-thumbnailer" + exe), bad, os.path.join(tmp, "x.png"), "64")
            crashes += a.returncode != 0 or b.returncode not in (0, 1)
    check(crashes == 0, f"damaged files: {crashes} crashes")
sys.exit(1 if fails else 0)
