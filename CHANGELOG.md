# Changelog

v3 uses a new file format. It does not open v1 or v2 files. v1.0.0 to v2.0.1 all read each other's older files.

## v3.0.0

- **New format:** every file starts with `UWU1` and holds named chunks. The old formats and their code are gone; old files are refused with a clear message.
- **Lossless (`LLF7`):** new photo codec, smaller and several times faster than v2. It codes 16 rows at once, and it recognises pictures that were once JPEG files, which makes them much smaller than other lossless formats do.
- **Lossy (`V6F5`):** tuned for how images look (texture-aware quantization). `--psnr` gives the lowest pixel error instead. Rewritten in single precision: opens and saves faster and needs less memory for decoding. The tools `MRL`, `TIMD` and `ITMP` were removed. Blocks are predicted with sharper interpolation and blended with their neighbours.
- **JPEG packing (`LLJ4`):** new coder, smaller and much faster than v2, with statistics learnt in advance, which helps small files most; it uses several threads for large files. Progressive JPEGs up to 256 megapixels (4:4:4), and those with unusual runs of empty blocks, are now packed too.
- **New abilities:** 9 to 16 bits (lossless), gray, HDR information, animation, tiles with region decoding, small previews, checking after encoding.
- **Windows:** `UwU-Setup.exe` with uninstaller, new converter and viewer, transparency in thumbnails, right-click menu. The converter puts a small preview into large pictures, so Explorer shows their thumbnails quickly.
- **PNG output:** new writer that uses all processor cores. Opening a lossy photo to PNG is about 6 times faster and the PNG is about 20% smaller.
- **New icon** for the Windows programs, `.uwu` files, the browser extension and Linux.
- **Other platforms:** new browser extension, npm package, Python wheel with a Pillow plugin, Linux thumbnailer in C++.
- **Phones, ARM and older PCs:** the lossless codec has its own fast code for ARM (NEON), PCs without AVX2 (SSE2) and browsers. In browsers, large lossless pictures are decoded on several cores.
- **Damage is noticed:** every part of a file has a checksum, so a damaged file gives an error instead of a wrong picture.
- **One interface:** `cpp/uwu_any.h` for C, `encode()` and `decode()` for Python. The old functions are gone.
- **Same output everywhere:** lossless files no longer depend on the number of processor cores.

## v2.0.1

- **Runs on normal PCs:** release builds need AVX2 instead of AVX-512, and refuse to load with a clear error on older CPUs. Files are byte-identical to `v2.0.0`.
- **Crash fix for lossy files:** `v2.0.0` kept a 1.1 MB table on the stack, so `V6` encode and decode crashed on any thread with a 1 MB stack (the Windows default). It is now on the heap, and `test_cpp.py` checks this.
- **Safer previews:** Windows thumbnails and the browser decoder refuse huge near-empty images; `v6_decode()` / `ll_decode()` accept `max_pixels=`.
- **Browser extension:** decodes in an extension-owned frame with a single-threaded build, so it no longer needs special site headers.
- **Cleanup:** removed about 1,300 lines of unused and profiling-only C++. `test_cpp.py` now checks that every sample file still decodes to the same pixels.
- **New AVIF check:** `V6` is no longer smaller than AVIF by `PSNR-Y` when AVIF is also tuned for `PSNR`. The README and paper 2 now say so.
- **Docs:** the bitstream spec and the benchmark tables below now match the code and the frozen data.

## v2.0.0

- **Lossless Alpha (`RGBA`) via `V6BX` `"ALPH"`:** `.png`/`.tga`/`.bmp` images with transparency preserve the alpha layer losslessly in both lossy and lossless `.uwu` modes (opaque images stay byte-identical with zero overhead).
- **Full Python & C ABI Parity:** Added ABI-safe `v6_encode_ext_c` + `box_wrap_alpha_c`, exposing `aq`, `aq_strength`, `aq_chroma_pct`, `psy_rd`, `psy_strength`, `threads`, and `encode_rgba()` / `decode_rgba()` in `codec_cpp.py`.
- **`1.29–1.33×` Faster Byte-Identical `LLF5` Decode:** Compact `IntMixer7::Arena`, L1-resident `Tables`, AVX2 `pred9` gather + `wupd`, and specialized `dec_ll5_m15_fast` (`0 B` size change, `−3 to −5 MB` peak RAM, `+2.7–8.2%` faster encode).

## v1.0.0

- First public release: lossless (`LLF5`), lossy (`V6F1`/`V6F2`), byte-exact JPEG recompression (`LLJ1`) and the metadata box (`V6BX`), with the Windows viewer, thumbnails and converter.
