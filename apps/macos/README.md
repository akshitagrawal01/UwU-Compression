# `.uwu` in the macOS Finder (Quick Look)

Source files for Finder thumbnails and the space-bar preview, with transparency, colour profile and rotation.

**Not tested:** these files were written without a Mac. They have never been compiled. The codec itself is compiled for macOS ARM64 (see [`apps/packaging/README.md`](../packaging/README.md)).

## Build (needs Xcode)

1. Build the codec:
   ```sh
   cmake -S cpp -B build -DCODEC_ARCH=portable
   cmake --build build --target codec_native
   ```
2. In Xcode, make a small macOS app (for example `UwUViewer`) with two extension targets: **Thumbnail Extension** and **Quick Look Preview Extension**.
3. Add `UwUDecoder.swift` to both, `ThumbnailProvider.swift` to the first and `PreviewProvider.swift` to the second.
4. Use `Info.plist` for the thumbnail target. In the preview target, set `NSExtensionPointIdentifier` to `com.apple.quicklook.preview` and `NSExtensionPrincipalClass` to `$(PRODUCT_MODULE_NAME).PreviewProvider`. The file type `io.uwu.image` must also be exported by the app itself.
5. In both targets, set the bridging header to `UwUBridge.h`, add `cpp/` to the header search paths, and embed and sign `build/codec_native.dylib`.
6. Start the app once, then run `qlmanage -r && qlmanage -r cache`.
