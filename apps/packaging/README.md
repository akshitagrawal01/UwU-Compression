# Packages

Scripts that make files to install or upload. Each result goes to the folder of its app; git ignores it. **Nothing here publishes anything.** The package names `uwu-codec` (Python) and `uwu-image` (npm) are suggestions; check that they are free before publishing.

| What | Command | Result |
| --- | --- | --- |
| Browser extension | `powershell apps/web/build_wasm.ps1`, then `python apps/packaging/build_extension.py` | Store zips for Chrome/Edge and Firefox (`--unpacked`: also folders for testing) |
| npm package | `powershell apps/web/build_wasm.ps1`, then `npm pack` in `apps/web/npm` | `uwu-image-*.tgz` |
| Python wheel | `python -m build --outdir apps/python` | `uwu_codec-*.whl` and source package |
| Linux wheels | `python -m cibuildwheel --output-dir apps/python` (needs Docker) | manylinux wheels |

The WebAssembly build needs Emscripten. The wheel needs a C++20 compiler: GCC or Clang, not Microsoft's `cl`. On Windows with MSYS2:

```powershell
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"; $env:CC = "gcc"; $env:CXX = "g++"; $env:CMAKE_GENERATOR = "Ninja"
python -m build --outdir apps/python
```

To put an existing (for example profile-guided) library in the wheel instead of compiling one, add `-Ccmake.define.CODEC_PREBUILT_LIB=<full path>`.

## Tests

- `python apps/python/test_wheel.py`: the installed wheel, with Pillow.
- `node apps/packaging/test_extension.mjs chrome|firefox <browser program>`: the extension in a real browser with an empty profile.
- `npm test` in `apps/web/npm`.
- `python apps/packaging/golden.py [library]`: decodes the sample files and encodes test pictures, and compares hashes with `apps/packaging/golden.json`. Every platform must give the same hashes. After an intended format change, run it once with `--update` and check in the new file.

## CI

`ci.yml` runs on each push; `release.yml` runs by hand or for a `v*` tag and makes a **draft** GitHub release with the files. It uploads nothing to PyPI, npm or browser stores.

| Platform | State |
| --- | --- |
| Windows x64, AVX2 | Built and run |
| Linux ARM64 | Cross compiled and run in an emulator |
| Linux x86-64, portable build | Cross compiled and run in an emulator without AVX2 |
| macOS ARM64 | Compiled only, never run |

The lossless photo coder has NEON code for ARM and SSE2 code for older PCs, which give the same files as AVX2. The rest is plain C++ that the compiler vectorises. Nobody has measured the speed on a real ARM computer yet.
