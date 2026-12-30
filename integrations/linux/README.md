# `.uwu` on the Linux desktop

- File type `image/x-uwu` (`uwu-mime.xml`) with its own icon
- Thumbnails in file managers such as Nautilus, Nemo, Caja and Thunar (`uwu-thumbnailer`)
- A gdk-pixbuf loader, so that GTK programs such as Eye of GNOME, gThumb and older image viewers open the files, with transparency, colour profile and rotation

## Install

```sh
# Debian/Ubuntu; other systems have similar packages
sudo apt install cmake g++ pkg-config libgdk-pixbuf-2.0-dev libgdk-pixbuf2.0-bin shared-mime-info
sh integrations/linux/install.sh
```

The codec is linked into both programs, so nothing else is needed at run time. Thumbnails are a small compiled program because many file managers run thumbnailers in a sandbox that sees only `/usr`.

## Packaging

```sh
cmake -S cpp -B build -DCMAKE_INSTALL_PREFIX=/usr -DCODEC_ARCH=portable -DCODEC_BUILD_LINUX_DESKTOP=ON
cmake --build build
DESTDIR=$PWD/pkg cmake --install build --component desktop
```

Run `update-mime-database /usr/share/mime` and `gdk-pixbuf-query-loaders --update-cache` in the package's install and remove scripts. Debian and Fedora do both by themselves through triggers.

## Limits

- Animations show their first frame.
- GNOME's new viewer (Loupe) and other programs based on glycin do not use gdk-pixbuf loaders. They would need a separate glycin loader.
- KDE programs use Qt image plugins, which do not exist for `.uwu`.

## Test

```sh
cmake --build build --target test_loader
python3 integrations/linux/test_desktop.py build/linux_desktop
```

The loader and the thumbnailer were tested on Windows with the real gdk-pixbuf library of MSYS2. They have not been run on a Linux desktop yet; `install.sh` has not been run at all.
