# UwU-Compression for Windows

`UwU-Setup.exe` installs everything: a viewer, a converter, thumbnails and a right-click menu for `.uwu` images.
It needs 64-bit Windows 10 or 11 and a processor with AVX2 (most PCs since about 2015).

The setup is not code-signed, so Windows SmartScreen may show "Windows protected your PC". Choose **More info**, then
**Run anyway**, if you got the file from this project.

## Installing

1. Start `UwU-Setup.exe` and choose **Only for me** (no administrator rights) or **For everyone on this PC**.
   Store apps such as Photos usually only see decoders that were installed for everyone.
2. Choose the folder and the parts you want.

To update, start the newer setup. It replaces the old version even while Explorer uses its files; old files that are
still in use are deleted at the next sign-in or restart. Explorer is never restarted for you. If a step fails, everything
is put back as it was. (A power cut in the middle is the exception: just run the setup again.)

To remove it: **Settings > Apps > Installed apps > UwU-Compression**. Only files that the setup installed are deleted. If another
program opened `.uwu` files before, it gets them back.

| Option | Meaning |
|---|---|
| `/S` | no window; errors go to the console, exit code 0 = OK, 1 = failed, 2 = unknown option, 740 = needs administrator rights |
| `/D=C:\folder` | where to install |
| `/ALLUSERS` | for everyone (start it from an administrator console) |
| `/NOTHUMBS` `/NOASSOC` `/NOMENU` `/NOSTARTMENU` | leave out a part |
| `/DESKTOP` | also add a desktop shortcut |
| `/uninstall` | remove the installed version (add `/S` for no window) |

## What you get

- **UwU Viewer**: zoom with the mouse wheel, drag to move, arrow keys for the next image, F11 for full screen, I for
  information, Ctrl+S to save as PNG or JPG. Transparent parts show a checkerboard. Animations play. It follows dark mode.
- **UwU Converter**: drop files or folders on it. Lossless, lossy with a quality slider, byte-exact JPEG packing, or back
  to PNG/JPG. It checks every file after converting, keeps EXIF, XMP and the colour profile, and never replaces a file
  unless you choose that and confirm it. It says so when a chosen format cannot keep something (JPG has no transparency).
- **Right-click menu** on PNG, JPG, BMP, TGA, PPM and .uwu files, also for many selected files. On Windows 11 it is under
  **Show more options**; the short menu only accepts programs from signed packages.
- **Thumbnails and preview pane** in Explorer, with transparency, and a WIC decoder for programs that use Windows' own
  image support. The converter puts a small preview (longest side 512) into pictures above 12 megapixels, so that their
  thumbnails are quick. Without a preview, thumbnails refuse files above 64 megapixels.
- `codec_cli.exe` for scripts.

PNG and JPG files keep opening with the programs you use now.

On PCs with an ARM processor the viewer and converter need Windows 11 24H2 or later (AVX2 emulation), and thumbnails do
not work.

## For developers

```powershell
..\..\cpp\build_pgo.ps1   # the codec first
.\build.ps1              # everything else, ends with UwU-Setup.exe in this folder
.\build\wic_selftest.exe ..\..\samples_uwu\*.uwu
```

(MSYS2 UCRT64 with g++ in `C:\msys64\ucrt64`; no other tools or libraries.)

| File | Content |
|---|---|
| `uwu_setup.cpp`, `uwu_install.hpp`, `uwu_payload.hpp`, `pack_payload.cpp` | setup and uninstaller (one source), install steps with undo, packed files |
| `uwu_reg.hpp` | every registry entry, in one list |
| `uwu_converter.cpp`, `uwu_job.hpp` | converter window and worker |
| `uwu_view.cpp` | viewer |
| `uwu_wic.cpp` | WIC decoder and thumbnail provider |
| `uwu_core.hpp`, `uwu_export.hpp`, `uwu_ui.hpp` | shared: loading the codec, files, metadata, PNG/JPG writing, window look |

The converter starts one worker process per file, and the worker loads `codec_native.dll` directly. So a cancel is immediate,
and a damaged file or a lack of memory can only fail that one file. A command-line call of `codec_cli.exe` could not
report as much and would write temporary files.

`-DUWU_TEST_HOOKS` builds send all registry changes to `HKCU\Software\UwUSetupTest` and all folders to `%UWU_TEST_ROOT%`,
and `UWU_TEST_FAIL` makes a step fail, to test the undo.
