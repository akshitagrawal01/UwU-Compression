"""Makes the icon files from apps/packaging/icon/uwu.svg (40 px and larger) and uwu-small.svg (below 40 px).

    python apps/packaging/make_icons.py      (needs Pillow, and rsvg-convert from librsvg on the PATH)

Writes apps/windows/uwu.ico and apps/browser/icons. Run only after changing the drawings, then build again.
Linux uses uwu.svg directly.
"""
import io
import os
import subprocess

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def draw(n):
    svg = os.path.join(ROOT, "apps", "packaging", "icon", "uwu.svg" if n >= 40 else "uwu-small.svg")
    png = subprocess.run(["rsvg-convert", "-w", str(n), "-h", str(n), svg], check=True, stdout=subprocess.PIPE).stdout
    return Image.open(io.BytesIO(png)).convert("RGBA")


sizes = (256, 128, 96, 64, 48, 40, 32, 24, 20, 16)
images = [draw(n) for n in sizes]
images[0].save(os.path.join(ROOT, "apps", "windows", "uwu.ico"), sizes=[(n, n) for n in sizes], append_images=images[1:])

ext = os.path.join(ROOT, "apps", "browser", "icons")
os.makedirs(ext, exist_ok=True)
for n in (16, 48, 128):
    draw(n).save(os.path.join(ext, f"{n}.png"), optimize=True)
