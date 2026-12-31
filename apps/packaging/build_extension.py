"""Builds the browser extension for Chrome/Edge and for Firefox.

    python apps/packaging/build_extension.py [--unpacked]

Run apps/web/build_wasm.ps1 first; only the standard library is needed. Writes one store-ready zip for
each to release, and with --unpacked also the folders ext-chrome and ext-firefox, to load while testing.
The same input gives the same zip, byte for byte. Nothing is uploaded.
"""
import json
import os
import shutil
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SRC = os.path.join(ROOT, "apps", "browser")
NPM = os.path.join(ROOT, "apps", "web", "npm")
OUT = os.path.join(ROOT, "release")

FILES = [
    "background.js", "content.js", "decoder.html", "decoder.js", "worker.js",
    "viewer.html", "viewer.css", "viewer.js",
    "icons/16.png", "icons/48.png", "icons/128.png",
    "uwu/index.js", "uwu/parts.js", "uwu/png.js", "uwu/dist/uwu_decoder.js", "uwu/dist/uwu_decoder.wasm",
]


def source(f):  # uwu/ is the npm package
    return os.path.join(NPM, f[4:]) if f.startswith("uwu/") else os.path.join(SRC, f)


def firefox_manifest(chrome):
    m = dict(chrome)
    del m["minimum_chrome_version"]
    # Firefox has background scripts instead of service workers.
    m["background"] = {"scripts": [chrome["background"]["service_worker"]]}
    m["browser_specific_settings"] = {
        "gecko": {
            "id": "uwu-viewer@local",
            # 142: the first version on computers and phones that knows data_collection_permissions.
            "strict_min_version": "142.0",
            "data_collection_permissions": {"required": ["none"]},
        }
    }
    return m


def build(name, manifest, unpacked):
    folder = os.path.join(OUT, f"ext-{name}")
    shutil.rmtree(folder, ignore_errors=True)
    for f in FILES:
        dst = os.path.join(folder, f)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(source(f), dst)
    shutil.copyfile(os.path.join(ROOT, "LICENSE"), os.path.join(folder, "LICENSE"))
    with open(os.path.join(folder, "manifest.json"), "w", encoding="utf-8", newline="\n") as fh:
        json.dump(manifest, fh, indent=2)
        fh.write("\n")

    path = os.path.join(OUT, f"uwu-viewer-{manifest['version']}-{name}.zip")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for f in sorted(FILES + ["LICENSE", "manifest.json"]):
            info = zipfile.ZipInfo(f, (1980, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o644 << 16
            with open(os.path.join(folder, f), "rb") as fh:
                z.writestr(info, fh.read())
    if not unpacked:
        shutil.rmtree(folder)
    print(f"{path} ({os.path.getsize(path)} bytes)")


if __name__ == "__main__":
    missing = [f for f in FILES if not os.path.isfile(source(f))]
    if missing:
        raise SystemExit("Missing: " + ", ".join(missing) + "\nRun apps/web/build_wasm.ps1 first.")
    with open(os.path.join(SRC, "manifest.json"), encoding="utf-8") as fh:
        chrome = json.load(fh)
    unpacked = "--unpacked" in sys.argv[1:]
    build("chrome", chrome, unpacked)
    build("firefox", firefox_manifest(chrome), unpacked)
