<img src="apps/packaging/icon/uwu.svg" width="96" height="96" alt="UwU-Compression icon">

# UwU-Compression (`.uwu`)

**An image format with four abilities in one small C++20 library: exact copies, small lossy files, animation, and byte-exact packing of existing JPEG files.**

`C++20` | `.uwu` (`image/x-uwu`) | `v3.0.0` | `MIT License`

---

## At a Glance

| Mode | What it does well | Where others are better |
| :--- | :--- | :--- |
| **Lossless** | On 30 everyday photos: 21% smaller than JPEG XL and 32% smaller than WebP at their default settings, and about 9 times faster to save. The gain is large for photos that were once JPEGs and small for others | WebP opens about 1.5 times faster; JPEG XL and WebP are supported by many programs |
| **Lossy** | On 30 everyday photos: about 22% smaller than AVIF at its default setting and 14% smaller than slow AVIF at equal quality, and opens more than twice as fast. On a harder mixed set the gain was 16% and 10% | Saving is no faster than default AVIF; AVIF tuned for `SSIM` or `PSNR` was 12–17% smaller at equal `PSNR-Y`; browsers open AVIF directly |
| **JPEG packing** | Makes existing `.jpg` files about 21% smaller and gives back exactly the same bytes; about as small as Lepton and faster in total on 49 test files | Lepton and JPEG XL are supported by more programs |

This is a young, single-author project. No browser or phone opens `.uwu` by itself, and the lossy mode needs a patent review before commercial use. **Keep your originals.**

> **v3 is a new format.** Files made with v1 or v2 do not open in v3, and the reverse. Convert old files back with the old version first.

---

## Quick Start

### Windows

Run **`UwU-Setup.exe`**. It installs a viewer, a converter with drag and drop, Explorer thumbnails and a right-click menu, for you only or for everyone on the PC. Remove it under **Settings > Apps > Installed apps**. It needs 64-bit Windows 10 or 11 and a processor with AVX2. The setup is not code-signed, so SmartScreen will probably warn you. Details: [apps/windows/README.md](apps/windows/README.md).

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
| **Lossy** | `V6F5` | Blocks from 64×64 to 4×4, 35 intra modes, chroma from luma, texture-aware quantization, two clean-up filters |
| **Packed JPEG** | `LLJ4` | Re-codes the JPEG's own numbers with predictions from the neighbouring blocks and adaptive tables that start with statistics learnt in advance, baseline and progressive |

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
- Speeds are rough: repeated runs often differed by 10–30%, sometimes more.
- Setup, commands, model and all other results: [Lossless in Detail](#lossless-in-detail).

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

### Lossy

Measured on 2027-01-01 with the current coder (`V6F5`). The last round of tuning used neither set. In the mixed set, the 2 CLIC photos, the 2 DIV2K photos and the 6 screenshots (drawn by our own script) come from older test sets that we ran often during development, so results on those may be a little too good.

**File size at equal quality, against `avifenc` 1.4.2 (aom 3.14.1) at its default setting.** Quality is `SSIMULACRA2`, averaged over scores 55 to 88:

| Codec | 30 everyday photos | 95% range | Mixed set, 21 pictures | 95% range |
| :--- | :---: | :---: | :---: | :---: |
| **UwU** | **`−21.8%`** | `−25.3` to `−18.7%` | **`−15.7%`** | `−26.4` to `−7.1%` |
| **UwU `--fast`** | **`−19.8%`** | `−23.4` to `−16.5%` | **`−12.6%`** | `−24.2` to `−2.9%` |
| AVIF default | `0` | – | `0` | – |
| AVIF slow (`-s 4 -d 10 -y 420 -a tune=iq`) | `−9.1%` | `−11.2` to `−7.1%` | `−6.8%` | `−12.1` to `−1.4%` |
| JPEG XL 0.11.2 | `+7.4%` | `+1.6` to `+14.4%` | `+38.4%` | `+17.1` to `+71.7%` |
| WebP 1.6.0 | `+39.4%` | `+33.9` to `+45.6%` | `+71.1%` | `+48.5` to `+106.6%` |
| Jpegli | `+53.5%` | `+39.7` to `+71.0%` | `+107.7%` | `+60.1` to `+176.7%` |
| JPEG (libjpeg-turbo 3.1.4.1, progressive) | `+71.4%` | `+55.7` to `+91.6%` | `+132.5%` | `+79.3` to `+205.9%` |

**The same files by two other metrics:**

| Codec | Everyday, `Butteraugli` | Everyday, `PSNR` | Mixed, `Butteraugli` | Mixed, `PSNR` |
| :--- | :---: | :---: | :---: | :---: |
| **UwU** | **`−26.7%`** | **`−21.1%`** | **`−13.3%`** | **`−6.6%`** |
| AVIF slow | `−14.4%` | `−5.8%` | `−5.9%` | `+1.2%` |

**Wins and losses:** on the everyday photos UwU was smaller than both AVIF settings for 30 of 30. On the mixed set it was smaller than default AVIF for 18 of 21 and than slow AVIF for 18 of 21; the three losses to slow AVIF are screenshots. The gain depends on the pictures: only 6% on the 10 camera photos of the mixed set, 29% on its 6 screenshots.

**Speed and memory,** at `SSIMULACRA2` 75, all programs on the same 4 cores, 4 pictures per set, program start and file access included:

| Codec | Everyday: save MP/s | Open MP/s | Memory | Mixed: save MP/s | Open MP/s | Memory |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **UwU** | `3.6` | `51.2` | 132 MB | `3.1` | `36.3` | 70 MB |
| **UwU `--fast`** | `5.5` | `52.8` | 132 MB | `5.5` | `39.5` | 70 MB |
| AVIF default | `3.8` | `18.6` | 196 MB | `3.3` | `17.5` | 107 MB |
| AVIF slow | `0.6` | `18.0` | 273 MB | `0.5` | `17.3` | 145 MB |
| JPEG XL | `2.8` | `39.1` | 290 MB | `2.0` | `31.6` | 273 MB |
| WebP | `6.7` | `47.8` | 65 MB | `6.7` | `37.5` | 34 MB |
| Jpegli | `21.4` | `43.4` | 84 MB | `20.8` | `37.2` | 44 MB |
| JPEG | `34.9` | `55.1` | 23 MB | `29.2` | `45.0` | 14 MB |

AVIF is opened to an uncompressed PNG because its tool cannot write PPM; the others are opened to PPM, which costs a little less.

**What to keep in mind:**

- The everyday photos are private and cannot be shared, so others cannot repeat that column. Most of them were JPEGs before.
- The mixed set has 25 pictures; three are 16-bit or have transparency and are not part of this lossy test, and one flat graphic is left out of the averages because UwU stored it exactly at every setting (in the smallest file).
- These are computed metrics. Nobody has compared the images in a controlled viewing test yet.

#### Older test with other AVIF tunings

Measured with the **previous** lossy coder (`V6F4`) on the 24 Kodak photos and not repeated. It is kept because it shows where AVIF is better.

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

### Speed, older test

Seconds per megapixel on a 4-core / 8-thread laptop on mains power, 5 CLIC photos (2K), median of 7 rounds in shuffled order. Program start and file access are included. Other programs used about 10–25% of the processor during the test, so treat these as approximate.

Both tables were measured with the previous coders (`LLF6` and `V6F4`); newer speeds are in the sections above.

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

The older size test with other AVIF tunings was made before a speed-up of the lossy encoder. Against that version, files are now about 0.2–0.5% larger at equal quality (median of 12 images), and about 1% with `--fast`.

### JPEG packing

25 JPEG files (10 camera photos of 10 to 18 MB, 15 smaller pictures), 4 cores, one run per codec:

| | UwU `LLJ4` | Lepton | JPEG XL (`cjxl -j 1 -e 7`) |
| :--- | :---: | :---: | :---: |
| Files it can pack | **25** | 24 | **25** |
| Space saved, 24 files that all three can pack | **`21.1%`** | `20.0%` | `18.4%` |
| Packing those 24 files, seconds | **`6.36`** | `7.62` | `14.11` |
| Unpacking those 24 files, seconds | **`5.48`** | `6.64` | `6.72` |
| Same bytes back | 25 of 25 | 24 of 24 | 25 of 25 |

Our file is smaller than Lepton's for 20 of the 24 files; the worst case is a 30 KB screenshot, 26% larger. The other programs on the PC used about a quarter of the processor during the test, so treat the times as approximate.

**25 everyday JPEGs** (private, so nobody else can repeat this; 13 phone and 3 camera photos, 6 sent by WhatsApp, 3 others). Not used for tuning:

| | UwU `LLJ4` | Lepton |
| :--- | :---: | :---: |
| Space saved, total | `23.8%` | **`23.9%`** |
| Space saved, average of the files | **`22.9%`** | `22.5%` |
| Smaller file on | **15 of 25** | 10 of 25 |

So the sizes are equal in practice: Lepton is slightly better on phone photos, we are better on small and re-saved ones. JPEG XL saved `21.0%` against our `23.8%` on the 20 files it accepted with our command.

**Speed against Lepton**, both as libraries in memory, 7 alternating runs, median, sum of the files:

| | Packing | Unpacking | We are faster on |
| :--- | :---: | :---: | :---: |
| 24 public files | **20% less time** | **9% less time** | 17 and 20 of 24 |
| 25 everyday files | **17% less time** | **18% less time** | 20 and 23 of 25 |

In the first table JPEG XL ran as a separate program including reading and writing files, so its times are a little too high. An earlier version of our coder was tuned with two of the 25 public photos.

---

## Lossless in Detail

Everything we know about the lossless mode, for people who want to study or check it. **State: locked on 2026-12-31.** The format `LLF7` stays as it is; changes are made only for faults.

### How it works

| Step | What happens |
| :--- | :--- |
| 1. Choose a model | Flat areas that end in hard edges mean a screenshot: also try the screen and match models. Otherwise the photo model |
| 2. Choose the colours | If at least 99% of sampled pixels are colours that a JPEG decoder can produce, store the original `YCbCr` values (`rct` 11). Otherwise try 4 reversible transforms on sample rows. From 90% on, `rct` 11 is also tried on 3 bands of the picture |
| 3. Split | One stripe per 2^19 pixels (up to 64). Each stripe can be decoded alone, so all cores can work. The number does not depend on the PC |
| 4. Predict | 16 rows at once, each 3 pixels behind the row above. Four experts guess every value in 1/8 steps |
| 5. Blend | The experts are weighted by about 1 / error^4 of their recent errors |
| 6. Code | The size of the error is one of 16 tokens. Its probabilities are the average of two adaptive tables; sign and low bits follow. 32 interleaved rANS states share one stream |
| 7. Protect | Every part of the file has a CRC-32 |

| Expert | How it guesses |
| :--- | :--- |
| Fixed | 4 simple rules (`N+W-NW`, `W+NE-N`, `1.5N-0.5NN`, `1.5W-0.5WW`), weighted by about 1 / error^2 |
| Filter per row | Learns after every pixel (NLMS), own weights for each of the 16 rows |
| Shared filter | Learns after every pixel (NLMS), one set of weights for all rows |
| Least squares | Fitted for every 64 steps from the 16 rows above |

| Parameter | Value |
| :--- | :--- |
| Neighbours per filter | 16 from the same channel, plus 4 from each earlier channel (16 / 20 / 24) |
| Contexts of table 1 | 32 levels of recent error × 8 sizes of the earlier channels' errors |
| Contexts of table 2 | 365 combinations of 3 gradients |
| Probability resolution | 15 bits for tokens, 10 bits for signs |
| Remembered colours (optional) | Table of 2^14 entries per channel. Used only if a trial saves more than about 0.4%, because decoding gets about 40% slower. `--fast` never uses it |
| Largest picture | 65535 pixels per side, 2^27 pixels (134 MP) in total |
| Extra bytes per file | 44, plus 4 for each stripe after the first (without metadata) |

Only integers and plain single-precision arithmetic in a fixed order are used, so AVX2, SSE2, ARM NEON, WebAssembly and plain C++ are meant to give the same files. The exact rules are in [docs/BITSTREAM_SPEC.md](docs/BITSTREAM_SPEC.md), sections 2 and 4, and in [`cpp/codec_ll_photo.cpp`](cpp/codec_ll_photo.cpp).

### Main test: 30 everyday pictures

| Setup | |
| :--- | :--- |
| Date | 2026-12-31 |
| Pictures | 30 private photos and graphics. 26 had been saved as JPEG before, 4 had not or were resized since. Never used for tuning |
| Preparation | The same for every codec: centre cut of at most 1536×1024 for sizes and 3072×2048 for speed, no resizing, metadata removed, stored as uncompressed PNG |
| Computer | Laptop, AMD Ryzen 9 7940HS with 4 cores / 8 threads active, 15 GB usable memory, Windows 11 (build 26320), mains power, "Balanced" power plan |
| Cores | Every program limited to the same 4 cores, one thread of each |
| Speed method | 4 pictures, one job at a time, random order, up to 3 rounds (fewer for slow codecs), middle value per picture. Program start and file access are included. Decoding writes uncompressed pixels |
| Load before the start | 10% (limit of the test: 12%) |
| Check | Every file was decoded and compared pixel by pixel: 210 of 210 exact |
| Our build | GCC 16.1, AVX2, profile-guided |

| Codec | Command |
| :--- | :--- |
| UwU v3.0.0 | `codec_cli encode in out --lossless --threads 4` (and `--fast`) |
| JPEG XL, `cjxl` 0.11.2 | `cjxl -d 0 --num_threads=4` (default effort 7) |
| WebP 1.6.0 | `cwebp -lossless -exact -mt` |
| WebP slow | `cwebp -lossless -exact -z 9 -mt` |
| AVIF, `avifenc` 1.4.2 with aom 3.14.1 | `avifenc -l -j 4` |
| PNG, `oxipng` 9.1.5 | `oxipng --strip all --threads 4` |

**Size**

| Codec | Total bytes | Total against UwU | Average per picture | 95% range of the average | Smallest to largest difference | UwU smaller on |
| :--- | ---: | :---: | :---: | :---: | :---: | :---: |
| **UwU** | **21,883,560** | – | – | – | – | – |
| UwU `--fast` | 21,957,084 | `+0.3%` | `+0.7%` | `0.0` to `+1.7%` | `0.0` to `+10.5%` | 2 of 30, others equal |
| JPEG XL | 27,558,125 | `+25.9%` | `+26.1%` | `+21.1` to `+31.4%` | `+2.8` to `+63.4%` | 30 of 30 |
| WebP slow | 32,190,912 | `+47.1%` | `+46.0%` | `+39.7` to `+52.5%` | `+4.5` to `+94.9%` | 30 of 30 |
| WebP | 32,313,410 | `+47.7%` | `+46.7%` | `+40.7` to `+52.8%` | `+6.6` to `+93.8%` | 30 of 30 |
| PNG | 44,603,054 | `+103.8%` | `+103.1%` | `+93.4` to `+112.0%` | `+25.8` to `+142.3%` | 30 of 30 |
| AVIF | 45,320,331 | `+107.1%` | `+113.1%` | `+99.2` to `+126.3%` | `+18.2` to `+183.3%` | 30 of 30 |

Plus means larger than UwU. "`+25.9%` larger" is the same as "UwU is 21% smaller".

| Average against UwU | JPEG XL | WebP | WebP slow | AVIF | PNG |
| :--- | :---: | :---: | :---: | :---: | :---: |
| 26 pictures that were JPEGs before | `+29.5%` | `+51.0%` | `+50.2%` | `+119.8%` | `+111.2%` |
| 4 pictures that were not, or were resized since | `+6.3%` | `+21.6%` | `+21.1%` | `+73.9%` | `+57.4%` |

If you still have the original `.jpg`, pack that file instead (see JPEG packing). That is smaller again than coding its pixels.

**Speed and memory**

| Codec | Encode, MP/s | Decode, MP/s | Peak memory |
| :--- | :---: | :---: | :---: |
| **UwU** | `10.9` | `18.7` | 62 MB |
| **UwU `--fast`** | `11.0` | `21.1` | 62 MB |
| AVIF | `1.9` | `9.4` | 230 MB |
| WebP | `1.2` | `28.8` | 194 MB |
| JPEG XL | `1.2` | `8.7` | 236 MB |
| PNG | `1.1` | not measured | 165 MB |
| WebP slow | `0.2` | `28.2` | 510 MB |

The slowest and fastest run of the same job differed by 1–34% when we encoded and by 8–60% when we decoded; for WebP by up to 13%. Large gaps are safe to quote, small ones are not.

### Decoding after the last speed-up

Made after the main test: about 4% less time for whole runs (5–8% inside the decoder), files unchanged. Four 4.5 to 6.3 MP pictures from the tuning set, median of 13 alternating runs, 4 cores:

| Picture | Before | Now | WebP |
| :--- | :---: | :---: | :---: |
| Detailed, former JPEG | 244 ms | **237 ms** | 283 ms |
| Detailed, resized | 239 ms | **219 ms** | 293 ms |
| Simpler, former JPEG | 234 ms | 228 ms | **207 ms** |
| Simpler, resized | 222 ms | 219 ms | **158 ms** |

### What each part is worth

Measured on small cuts of the 33 tuning pictures (9,456,492 bytes in total, without remembered colours). Speed: change of decoding time in the same program, accurate to about 1–2%.

| Change | Size | Decoding time |
| :--- | :---: | :---: |
| Without the filter per row | `+0.53%` | `−6.2%` |
| Without the shared filter | `+0.51%` | `−5.1%` |
| Least squares every 128 steps from half the samples | `+0.24%` | `−4.3%` |
| Least squares from half the samples | `+0.14%` | no clear gain |
| AVX-512 instead of AVX2 | same file | `−1.7%` |

None was adopted: the files would grow and WebP would still decode simple pictures faster.

**Tuning set.** 33 pictures (37 MP: former JPEGs, clean resized ones, and ones saved again like messaging apps do). The codec was tuned on these, so they flatter it:

| | UwU `LLF7` | `--fast` | Previous coder `LLF6` | JPEG XL `-e 7` |
| :--- | :---: | :---: | :---: | :---: |
| Total | **9.449 MB** | 9.481 MB | 10.754 MB | 11.276 MB |
| Clean pictures, average | – | | `+0.2%` | `+6.9%` |
| Former JPEGs, average | – | | `+21%` | `+35.9%` |

So nearly all of the progress over `LLF6` is on former JPEGs.

### Browsers, phones and older PCs

| Platform | Result | State |
| :--- | :--- | :--- |
| Chrome 159 | 6.3 MP lossless picture: about 0.65 s with workers, 1.7 s with one core; the first one takes about 1 s | Tested, pixels exact |
| Edge 160 | The same picture: about 0.75 s with workers, 1.9 s with one core. A second picture took 1.1–1.6 s | Tested, pixels exact |
| PCs without AVX2 | About 4 times faster than the old fallback code. The Windows release still needs AVX2; build with `-DPORTABLE=ON` | Same files as AVX2 |
| ARM (NEON) | Compiles, and gives the same files with simulated instructions | **Speed never measured on a real device** |
| Firefox | – | **This version has not been confirmed in it yet** |

### Safety tests

| Test | Result |
| :--- | :--- |
| Round trip of 15,000 random small pictures with odd sizes, under memory guards | 0 errors |
| 90,000 damaged streams given directly to the decoder, below the checksum | 0 crashes |
| One wrong bit in every byte of 5 kinds of `.uwu` file | Every one gives an error |
| `test_cpp.py`: 189 checks, with 300 damaged files per file kind | All passed |

### What we do not know

- **Clean photos:** only 4 in the main test. The lead there is small and uncertain.
- **Repeatability:** the 30 pictures are private, so others cannot repeat the main test. A study with public pictures is still needed.
- **Slower settings:** JPEG XL ran at its default effort. `-e 9` makes somewhat smaller files and is much slower.
- **Other computers:** all speeds come from one laptop, and only 4 pictures were timed.
- **Former JPEGs:** the big gain needs untouched pixels. Resizing or editing the picture removes it.

---

## Platforms

| Platform | State |
| :--- | :--- |
| [Windows](apps/windows/README.md) | Setup, viewer, converter, thumbnails, right-click menu |
| [Chrome, Edge, Firefox extension](apps/browser/README.md) | Works in all three (newest version checked in Chrome and Edge); not in the stores |
| [npm package](apps/web/README.md) and [Python wheel](apps/packaging/README.md) | Built and tested; not published |
| [Linux desktop](apps/linux/README.md) | Thumbnailer and image loader; not yet run on a Linux desktop |
| [macOS Quick Look](apps/macos/README.md) | Source only, never compiled |

---

## Testing

```powershell
py -3.12 .\test_cpp.py                                      # round trips, features, sample files, damaged files
py -3.12 .\apps\packaging\golden.py                          # same output on every platform?
```

---

## Limits

- Lossy images are 8-bit only; more bits need lossless mode.
- Region decoding is only quick for files made with `--tile`, which adds up to about 3% to the size.
- A lossy tiled image at strong compression can show tile borders in smooth areas. Use tiles of 512 or more and `q` up to about 20.
- **Patents:** the lossy mode uses methods related to HEVC, VVC and AV1 that may be patented, and the lossless mode uses rANS coding, which also needs a check. A build with `V6_CONSERVATIVE_ONLY` leaves out the lossy tools we consider most risky. Read [docs/PATENT_REVIEW.md](docs/PATENT_REVIEW.md) before commercial use. It is an engineering list, not legal advice.

---

[Changelog](CHANGELOG.md) · [Contributing](CONTRIBUTING.md) · [Citation](CITATION.cff) · [MIT License](LICENSE), Copyright (c) 2026 Akshit Agrawal
