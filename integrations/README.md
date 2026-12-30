# `.uwu` on other platforms

| Platform | Folder | State |
| --- | --- | --- |
| Chrome, Edge, Firefox | [`browser_ext/`](browser_ext/README.md) | Tested in real browsers |
| Linux desktop | [`linux/`](linux/README.md) | Loader and thumbnailer tested on Windows with the real gdk-pixbuf; not yet run on a Linux desktop |
| macOS Finder | [`macos/`](macos/README.md) | Source only, never compiled |
| Web pages, Node.js | [`../wasm/`](../wasm/README.md) | npm package, tested, not published |
| Python and Pillow | [`../packaging/`](../packaging/README.md) | Wheel, tested on Windows, not published |

Windows is in [`../windows_wic/`](../windows_wic/README.md).

All of them use the same small C interface, [`cpp/uwu_any.h`](../cpp/uwu_any.h). Every `.uwu` file starts with the 4 bytes `UWU1`; the media type is `image/x-uwu`.
