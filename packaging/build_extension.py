"""Builds the browser extension for Chrome/Edge and for Firefox.

    python packaging/build_extension.py      (after wasm/build_wasm.ps1; only the standard library is needed)

Writes to packaging/out: the unpacked folders ext-chrome and ext-firefox (to load while testing) and one
store-ready zip for each. The same input gives the same zip, byte for byte. Nothing is uploaded.
"""
import json
import os
import shutil
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "integrations", "browser_ext")
OUT = os.path.join(ROOT, "packaging", "out")

FILES = [
    "background.js", "content.js", "decoder.html", "decoder.js", "worker.js",
    "viewer.html", "viewer.css", "viewer.js",
    "icons/16.png", "icons/48.png", "icons/128.png",
    "uwu/index.js", "uwu/parts.js", "uwu/png.js", "uwu/dist/uwu_decoder.js", "uwu/dist/uwu_decoder.wasm",
]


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


def build(name, manifest):
    folder = os.path.join(OUT, f"ext-{name}")
    shutil.rmtree(folder, ignore_errors=True)
    for f in FILES:
        dst = os.path.join(folder, f)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(os.path.join(SRC, f), dst)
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
    print(f"{path} ({os.path.getsize(path)} bytes)")


if __name__ == "__main__":
    missing = [f for f in FILES if not os.path.isfile(os.path.join(SRC, f))]
    if missing:
        raise SystemExit("Missing: " + ", ".join(missing) + "\nRun wasm/build_wasm.ps1 first.")
    with open(os.path.join(SRC, "manifest.json"), encoding="utf-8") as fh:
        chrome = json.load(fh)
    build("chrome", chrome)
    build("firefox", firefox_manifest(chrome))
