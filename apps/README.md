# Apps

Everything that opens or makes `.uwu` files, one folder each. The codec itself is in [`cpp/`](../cpp). The finished file of each app (setup, zip, package) is made in the same folder; git ignores it.

| For | Folder | State |
| --- | --- | --- |
| Windows | [`windows/`](windows/README.md) | Setup, viewer, converter, thumbnails |
| Chrome, Edge, Firefox | [`browser/`](browser/README.md) | Tested in real browsers |
| Web pages, Node.js | [`web/`](web/README.md) | npm package, tested, not published |
| Python and Pillow | [`python/`](python/README.md) | Wheel, tested on Windows, not published |
| Linux desktop | [`linux/`](linux/README.md) | Loader and thumbnailer tested on Windows with the real gdk-pixbuf; not yet run on a Linux desktop |
| macOS Finder | [`macos/`](macos/README.md) | Source only, never compiled |
| Building packages | [`packaging/`](packaging/README.md) | Scripts, icons and cross-platform checks |

All of them use the same small C interface, [`cpp/uwu_any.h`](../cpp/uwu_any.h). Every `.uwu` file starts with the 4 bytes `UWU1`; the media type is `image/x-uwu`.
