# Browser extension for `.uwu` images

Shows `.uwu` pictures on web pages in Chrome, Edge and Firefox, with transparency and animation.
The button of the extension opens a viewer page for `.uwu` files on your computer; it can save them as PNG or as the original JPEG.
Nothing leaves your computer.

## Build

1. `apps/web/build_wasm.ps1` (needs [Emscripten](https://emscripten.org)) makes the decoder.
2. `python apps/packaging/build_extension.py` makes, in this folder:
   - `uwu-viewer-<version>-chrome.zip` (Chrome Web Store and Edge Add-ons) and `...-firefox.zip` (addons.mozilla.org)
   - with `--unpacked` also `ext-chrome/` and `ext-firefox/`: folders to load while testing

The two builds differ only in `manifest.json`: Firefox uses background scripts where Chrome uses a service worker.

## Load it for testing

Build with `--unpacked` first.

- Chrome: `chrome://extensions`, Edge: `edge://extensions`. Turn on Developer mode, choose **Load unpacked** and pick `apps/browser/ext-chrome`.
- Firefox 142 or newer: `about:debugging#/runtime/this-firefox`, **Load Temporary Add-on**, pick `apps/browser/ext-firefox/manifest.json`. It is removed when Firefox closes. A permanent install needs signing by Mozilla.

`node apps/packaging/test_extension.mjs chrome|firefox <path to the browser>` tests the build in a real browser with an empty profile.

## What works

- `<img src>`, `srcset`, `<picture>` with `<source type="image/x-uwu">`, and images that a page adds or changes later
- `.uwu` files under another name: an image that failed to load is recognised by its first 4 bytes
- Files are loaded when the image comes near the visible part of the page. If the page has a working JPEG or PNG for the same place, it stays

## What does not work

- **Images from another site without CORS headers.** The page can read the decoded picture, so the extension only fetches what the page itself may fetch. Lifting this would let any page read pictures of other sites.
- In Firefox, pages whose content policy (`connect-src`) forbids downloads by scripts
- CSS background images, images inside shadow DOM
- Opening a `.uwu` link in a tab: the browser downloads the file. Open it with the viewer page
- Pictures above 64 million pixels, and tiny files that claim to be huge, are refused

## Files

| File | Job |
| --- | --- |
| `content.js` | Finds images in pages and fetches the files |
| `decoder.html`, `decoder.js` | Hidden frame of the extension; web pages may not start an extension's worker, this frame may |
| `worker.js` | Decodes off the main thread with the npm package from `apps/web/npm` |
| `viewer.*`, `background.js` | Viewer page and the button that opens it |
| [`STORE.md`](STORE.md), [`PRIVACY.md`](PRIVACY.md) | Text for the store pages |
