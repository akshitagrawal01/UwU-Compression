<img src="packaging/icon/uwu.svg" width="96" height="96" alt="UwU-Compression icon">

# UwU-Compression (`.uwu`)

**An image format with four abilities in one small C++20 library: exact copies, small lossy files, animation, and byte-exact packing of existing JPEG files.**

`C++20` | `.uwu` (`image/x-uwu`) | `v3.0.0` | `MIT License`

---

## At a Glance

| Mode | What it does well | Where others are better |
| :--- | :--- | :--- |
| **Lossless** | On 30 everyday photos: 21% smaller than JPEG XL and 32% smaller than WebP at their default settings, and about 9 times faster to save. The gain is large for photos that were once JPEGs and small for others | WebP opens about 1.5 times faster; JPEG XL and WebP are supported by many programs |
| **Lossy** | Smaller than AVIF (speed 4, default settings) at equal quality: about 10–15% by `SSIMULACRA2`, 0–8% by most other metrics | AVIF tuned for `SSIM` or `PSNR` is 12–17% smaller at equal `PSNR-Y`; browsers open AVIF directly |
| **JPEG packing** | Makes existing `.jpg` files about 21% smaller and gives back exactly the same bytes; faster than Lepton in total on 24 test files | Lepton and JPEG XL are supported by more programs |

This is a young, single-author project. No browser or phone opens `.uwu` by itself, and the lossy mode needs a patent review before commercial use. **Keep your originals.**

> **v3 is a new format.** Files made with v1 or v2 do not open in v3, and the reverse. Convert old files back with the old version first.

---

## Quick Start

### Windows

Run **`UwU-Setup.exe`**. It installs a viewer, a converter with drag and drop, Explorer thumbnails and a right-click menu, for you only or for everyone on the PC. Remove it under **Settings > Apps > Installed apps**. It needs 64-bit Windows 10 or 11 and a processor with AVX2. The setup is not code-signed, so SmartScreen will probably warn you. Details: [windows_wic/README.md](windows_wic/README.md).

### Command line

```powershell
codec_cli encode photo.png  out.uwu 12                    # lossy; smaller number = better quality
codec_cli encode photo.png  out.uwu --lossless            # exact pixels, 8 to 16 bits; add --fast for quicker
codec_cli encode photo.jpg  out.uwu --lossless            # packs the JPEG file; decode gives the same bytes
codec_cli anim   out.uwu a.png b.png c.png --delay 80     # animation
codec_cli decode out.uwu    restored.png
codec_cli info   out.uwu
```

Useful options: `--psnr` (lowest pixel error instead of best looks), `--fast`, `--realtime`, `--tile 512` (quick region decoding), `--preview 256`, `--verify`, `--strip` (no metadata). `codec_cli --help` lists everything.

It reads PNG, JPG, BMP, TGA, PPM and PGM. Colour profile, EXIF, XMP and transparency are kept.

### Python ([codec_cpp.py](codec_cpp.py))

```python
import numpy as np
from PIL import Image
import codec_cpp as uwu

img = np.array(Image.open("photo.png").convert("RGB"))
small = uwu.encode(img, q=12)                 # lossy
exact = uwu.encode(img, lossless=True)        # lossless; uint16 arrays work too
assert np.array_equal(uwu.decode(exact), img)

packed = uwu.pack_jpeg(open("photo.jpg", "rb").read())
original = uwu.unpack_jpeg(packed)            # the same bytes
```

Also: `encode_animation`, `frames`, `decode_region`, `decode_preview`, `info`, `get_chunk`. For downloads and thumbnails use `decode(blob, untrusted=True, max_pixels=...)`.

### Build

```powershell
powershell -ExecutionPolicy Bypass -File .\cpp\build.ps1       # Windows, MSYS2 UCRT64 g++
powershell -ExecutionPolicy Bypass -File .\cpp\build_pgo.ps1   # release build (slower to make, faster to run)
```
```bash
cmake -S cpp -B build -DPORTABLE=ON && cmake --build build -j  # Linux and macOS, GCC 13+ or Clang 16+
```

---

## What's Inside

Every file starts with `UWU1` and named chunks. The image data is one of these:

| Mode | Payload | Main ideas |
| :--- | :---: | :--- |
| **Lossless, 8-bit colour** | `LLF7` | Blended predictors that learn while coding, 16 rows at once, adaptive models with a fast rANS coder; the original colour values of pictures that were once JPEGs; a separate screen mode with palette, colour cache and 2-D matching |
| **Lossless, gray and 9–16 bits** | `UHB1` | Learned prediction and mixed adaptive models; HDR colour information (PQ, HLG) is kept |
| **Lossy** | `V6F4` | Blocks from 64×64 to 4×4, 35 intra modes, chroma from luma, texture-aware quantization, two clean-up filters |
| **Packed JPEG** | `LLJ3` | Re-codes the JPEG's own numbers with predictions from the neighbouring blocks and adaptive tables, baseline and progressive |

The container adds transparency (always exact), animation, tiles, a small preview, and ICC, EXIF, XMP and HDR data. The full format is in [docs/BITSTREAM_SPEC.md](docs/BITSTREAM_SPEC.md). Example files are in [samples_uwu/](samples_uwu/).

Output does not depend on the number of threads or the processor.

---

## Benchmarks (v3.0.0)

Negative `%` = our files are smaller. Each table says what was compared. These are first v3 measurements on small sets; a larger study has not been run yet.

### Lossless, exact pixels checked

30 everyday photos and pictures (private, so nobody else can repeat this test; none was used for tuning). 26 of them had been saved as JPEG before. Sizes are for a centre cut of at most 1536×1024, speeds for 4 larger cuts on 4 cores of a laptop on mains power. Every codec returned every pixel. Default settings.

| Codec | Total size | Encode, MP/s | Decode, MP/s | Peak memory |
| :--- | :---: | :---: | :---: | :---: |
| **UwU v3** | **21.9 MB** | `10.9` | `18.7` | 62 MB |
| **UwU v3 `--fast`** | 22.0 MB | `11.0` | `21.1` | 62 MB |
| JPEG XL 0.11 | 27.6 MB | `1.2` | `8.7` | 236 MB |
| WebP 1.6 | 32.3 MB | `1.2` | **`28.8`** | 194 MB |
| PNG (`oxipng`) | 44.6 MB | `1.1` | – | 165 MB |
| AVIF 1.4 | 45.3 MB | `1.9` | `9.4` | 230 MB |

| Average difference to UwU | JPEG XL | WebP |
| :--- | :---: | :---: |
| 26 pictures that were JPEGs before | `+29.5%` | `+51.0%` |
| 4 pictures that were not, or were resized since | `+6.3%` | `+21.6%` |

- Most of the lead comes from pictures that were once JPEGs, because `LLF7` recognises them. Four other pictures are too few for a firm number.
- Speeds are rough: repeated runs often differed by 10–30%.

Public sets, measured with the **previous** lossless coder (`LLF6`) and not repeated yet. On clean photos the new coder gives about the same sizes:

| Images | vs `cjxl -e 9` | vs WebP lossless `-z 9` | Smaller than `cjxl -e 9` on |
| :--- | :---: | :---: | :---: |
| **CLIC**, 20 photos (2K) | **`−3.0%`** | **`−12.5%`** | 20 of 20 |
| **DIV2K**, 20 photos (2K) | **`−2.2%`** | **`−14.0%`** | 19 of 20 |
| **Kodak**, 24 photos | **`−15.9%`** | **`−23.4%`** | 24 of 24 |
| **Screens**, 12 images we generated | **`−21.8%`** | **`−6.9%`** | 8 of 12 |

- Do not expect the Kodak number on your own photos. Those files use only part of the colour values, which the coder detects, and 6 Kodak photos were used for tuning. The 2K rows are the realistic ones.
- `--fast` files are 1.7–1.9% larger on the 2K sets, still smaller than `cjxl -e 9`.
- The sizes of the other codecs were recorded for v1 on the same images.

### Lossy, Kodak, 24 photos

Median file size difference at equal quality (BD-rate), all AVIF at `avifenc` speed 4:

| AVIF setting | `PSNR-Y` | `PSNR-RGB` | `SSIM` | `MS-SSIM` | `SSIMULACRA2` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| Default, 8-bit | **`−3.5%`** | **`−9.6%`** | **`−3.3%`** | **`−7.5%`** | **`−15.3%`** |
| Default, 10-bit | **`−2.9%`** | **`−8.4%`** | **`−2.7%`** | **`−6.3%`** | **`−13.5%`** |
| `tune=ssim`, 10-bit | `+11.7%` | **`−2.6%`** | `+2.5%` | **`−9.7%`** | **`−21.1%`** |
| `tune=psnr`, 10-bit | `+12.8%` | **`−0.9%`** | **`−1.9%`** | **`−15.1%`** | **`−24.3%`** |

**10 other photos** (public pictures that were never used for tuning; the wins are smaller here and `PSNR-Y` is a tie):

| AVIF setting | `PSNR-Y` | `PSNR-RGB` | `SSIM` | `MS-SSIM` | `SSIMULACRA2` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| Default, 10-bit | **`−0.1%`** | **`−5.7%`** | **`−1.6%`** | **`−2.9%`** | **`−10.2%`** |
| `tune=ssim`, 10-bit | `+17.0%` | `+1.0%` | `+4.0%` | **`−10.7%`** | **`−20.1%`** |

These are computed metrics. Nobody has compared the images in a controlled viewing test yet.

### Speed

Seconds per megapixel on a 4-core / 8-thread laptop on mains power, 5 CLIC photos (2K), median of 7 rounds in shuffled order. Program start and file access are included. Other programs used about 10–25% of the processor during the test, so treat these as approximate.

The lossless rows were measured with the previous coder (`LLF6`); newer lossless speeds are in the table above.

| Lossless, 8 threads | Encode | Decode |
| :--- | :---: | :---: |
| **UwU v3** | `0.106` | `0.089` |
| **UwU v3 `--fast`** | `0.087` | `0.063` |
| JPEG XL `-e 7` | `2.996` | `0.072` |

An earlier run (3 photos, 5 rounds) had UwU v2.0.1 at `0.370` / `0.192`. With one thread, v3 needed `0.363` / `0.275`, JPEG XL `-e 7` `3.449` / `0.295`.

| Lossy, 8 threads | Encode (PPM) | Decode (PPM) | Encode (PNG) | Decode (PNG) |
| :--- | :---: | :---: | :---: | :---: |
| **UwU v3** | `0.146` | `0.022` | `0.170` | `0.228` |
| **UwU v3 `--fast`** | `0.088` | `0.023` | `0.115` | `0.225` |
| JPEG XL `-e 7` | `0.324` | `0.025` | `0.348` | `0.116` |
| AVIF speed 4, 10-bit | – | – | `0.944` | `0.362` |

PPM files are not compressed, so those columns show the codec itself. AVIF's tool cannot write PPM. Our times in the last column are from before the new PNG writer: on 3 other CLIC photos it cut lossy decoding to PNG from `0.274` to `0.045`, with JPEG XL at `0.131`. Every codec ran at one medium quality setting; the settings do not give exactly the same quality.

The size comparison above was made before the last speed-up of the lossy encoder. Against that version, files are now about 0.2–0.5% larger at equal quality (median of 12 images), and about 1% with `--fast`.

### JPEG packing

25 JPEG files (10 camera photos of 10 to 18 MB, 15 smaller pictures), 4 cores, one run per codec:

| | UwU `LLJ3` | Lepton | JPEG XL (`cjxl -j 1 -e 7`) |
| :--- | :---: | :---: | :---: |
| Files it can pack | **25** | 24 | **25** |
| Space saved, 24 files that all three can pack | **`20.9%`** | `20.0%` | `18.4%` |
| Packing those 24 files, seconds | **`5.96`** | `7.34` | `13.76` |
| Unpacking those 24 files, seconds | **`5.02`** | `6.36` | `6.60` |
| Same bytes back | 25 of 25 | 24 of 24 | 25 of 25 |

Our file is smaller than Lepton's for 19 of the 24 files and larger for 5; the worst case is a 30 KB screenshot, 23% larger. In a second test with 7 alternating runs we were faster than Lepton on 21 of 24 files when packing and on 18 of 24 when unpacking (16% and 15% less time in total). JPEG XL ran as a separate program including reading and writing files, the other two as libraries in memory, so its times are a little too high. An earlier version of our coder was tuned with two of the 25 photos.

---

## Platforms

| Platform | State |
| :--- | :--- |
| [Windows](windows_wic/README.md) | Setup, viewer, converter, thumbnails, right-click menu |
| [Chrome, Edge, Firefox extension](integrations/browser_ext/README.md) | Works in all three; not in the stores |
| [npm package](wasm/README.md) and [Python wheel](packaging/README.md) | Built and tested; not published |
| [Linux desktop](integrations/linux/README.md) | Thumbnailer and image loader; not yet run on a Linux desktop |
| [macOS Quick Look](integrations/macos/README.md) | Source only, never compiled |

---

## Testing

```powershell
py -3.12 .\test_cpp.py                                      # round trips, features, sample files, damaged files
py -3.12 .\packaging\golden.py                              # same output on every platform?
```

---

## Limits

- Lossy images are 8-bit only; more bits need lossless mode.
- Region decoding is only quick for files made with `--tile`, which adds up to about 3% to the size.
- A lossy tiled image at strong compression can show tile borders in smooth areas. Use tiles of 512 or more and `q` up to about 20.
- **Patents:** the lossy mode uses methods related to HEVC, VVC and AV1 that may be patented, and the lossless mode uses rANS coding, which also needs a check. A build with `V6_CONSERVATIVE_ONLY` leaves out the lossy tools we consider most risky. Read [docs/PATENT_REVIEW.md](docs/PATENT_REVIEW.md) before commercial use. It is an engineering list, not legal advice.

---

[Changelog](CHANGELOG.md) · [Contributing](CONTRIBUTING.md) · [Citation](CITATION.cff) · [MIT License](LICENSE), Copyright (c) 2026 Akshit Agrawal
