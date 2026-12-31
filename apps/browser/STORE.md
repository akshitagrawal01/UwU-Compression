# Text for the store pages

**Name:** UwU Image Viewer

**Short description (up to 132 characters):**
Shows .uwu images on web pages and opens .uwu files from your computer. Everything runs on your device.

**Description:**

UwU Image Viewer lets your browser show pictures in the open .uwu format.

- .uwu images on web pages appear like any other picture, with transparency and animation
- Click the button to open .uwu files from your computer, and save them as PNG or as the original JPEG
- Pictures are decoded on your device. Nothing is collected or uploaded

Good to know: images from another website are shown only if that website allows it (CORS). Pictures above 64 million pixels are not opened.

The source code is open (MIT licence).

**Category:** Photos / Tools

**Single purpose (Chrome):** Show images in the .uwu format.

**Reasons for access**

- *Content script on all sites:* a .uwu image can be on any website. The script only looks for images and replaces those that the browser cannot show.
- *Remote code:* none. The decoder (WebAssembly) is inside the package.
- *Data use:* none collected.

**Note for reviewers:** `uwu/dist/uwu_decoder.wasm` and `uwu_decoder.js` are built from `cpp/` and `apps/web/` of the source repository with `apps/web/build_wasm.ps1` (Emscripten 7.0.5). The other files are not minified. Mozilla asks for the source of such files: upload the repository as a source archive.

**Still to do by a person:** developer account, screenshots (1280 x 800), a public address for the privacy statement, and checking that the name is free. For Firefox, the add-on id `uwu-viewer@local` in `apps/packaging/build_extension.py` cannot be changed after the first upload.
