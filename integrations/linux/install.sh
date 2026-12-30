#!/bin/sh
# Builds and installs .uwu support for all users of this Linux computer: file type, thumbnails and gdk-pixbuf.
# Needs cmake, a C++20 compiler, pkg-config and the gdk-pixbuf development files. Asks for sudo to install.
#   ./install.sh            install to /usr/local
#   PREFIX=/usr ./install.sh
set -eu

here="$(cd "$(dirname "$0")" && pwd)"
build="${BUILD_DIR:-$here/build}"
prefix="${PREFIX:-/usr/local}"

cmake -S "$here/../../cpp" -B "$build" -DCMAKE_INSTALL_PREFIX="$prefix" -DCODEC_ARCH=portable \
    -DCODEC_BUILD_CLI=OFF -DCODEC_BUILD_LINUX_DESKTOP=ON
cmake --build "$build" --parallel
sudo cmake --install "$build" --component desktop

# Tell the desktop about the new files.
sudo update-mime-database "$prefix/share/mime"
query="$(pkg-config --variable=gdk_pixbuf_query_loaders gdk-pixbuf-2.0)"
sudo "${query:-gdk-pixbuf-query-loaders}" --update-cache
echo "Installed. Log out and in again to see thumbnails. The file list for removal: $build/install_manifest_desktop.txt"
