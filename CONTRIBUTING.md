# Contributing to UwU-Compression

Thank you for your interest in contributing to **UwU-Compression** (`.uwu`). This guide covers prerequisites, building, required engineering invariants, and verification.

## Prerequisites

- **C++20 compiler**: GCC 13+ (tested with MSYS2 UCRT64 GCC 16), Clang 16+ (tested with Clang 22.1.7), or MSVC with C++20 support.
- **CMake 3.16+** (for Linux/macOS or cross-platform builds).
- **Python 3.12+** with `numpy` and `Pillow` for running the test and verification suite.

## Building

### Windows (MSYS2 UCRT64 `g++`)

```powershell
powershell -ExecutionPolicy Bypass -File .\cpp\build.ps1
```

This builds `cpp/codec_native.dll` and `cpp/codec_cli.exe`. For a profile-guided LTO build trained on the tuning set, use [cpp/build_pgo.ps1](cpp/build_pgo.ps1).

`build.ps1` and `build_pgo.ps1` make AVX2 builds by default. `-Native` tunes for your own CPU and may use AVX-512: never publish a `-Native` build.

### Linux / macOS (CMake)

```bash
cmake -S cpp -B build
cmake --build build -j
```

Pass `-DPORTABLE=ON` when distributing binaries to avoid `-march=native` crashes on older x86-64 CPUs:

```bash
cmake -S cpp -B build -DPORTABLE=ON
cmake --build build -j
```

## Mandatory Rules

Every pull request must uphold these invariants:

1. **Deterministic floating-point math**: Always compile with `-ffp-contract=off`. **Never** enable `-ffast-math` or FMA contraction — the `V6` decoder must reproduce encoder floating-point operations bit-for-bit.
2. **Zero compiler warnings**: Build cleanly with `-Wall -Wextra` (`0` warnings) on both GCC and Clang.
3. **Byte-exact parity**:
   - **AVX2 vs SSE2** (`-march=x86-64-v3` and `-march=x86-64`) must produce byte-identical outputs.
   - **GCC vs Clang** must produce byte-identical encode and decode outputs (`enc_diff=0`, `dec_diff=0`).
4. **File format changes**: a payload whose format changes gets a new magic, and old or unknown files must be refused with a clear error, never shown as garbage. Update [docs/BITSTREAM_SPEC.md](docs/BITSTREAM_SPEC.md), then regenerate `samples_uwu/` (`test_cpp.py --make-samples`) and `apps/packaging/golden.json`.
5. **Round-trip and fuzz testing**: Run the C++ test and child-process fuzz suite before submitting:

```powershell
py -3.12 .\test_cpp.py --fuzz 400
```

## Patent & Standards Review Note

The lossy `V6` codec includes independent C++20 implementations of concepts inspired by modern video/image coding standards (for example `ALF`, `BT`, `DST-VII`/`MTS`, `WPP`). Some of these may overlap active patent pools; the lossless codecs and the container appear to have lower exposure, apart from the rANS coder in `LLF7`. Please review [docs/PATENT_REVIEW.md](docs/PATENT_REVIEW.md) before proposing new standard-derived coding tools or commercial/royalty-free claims. (That document is a technical inventory, not legal advice.)
