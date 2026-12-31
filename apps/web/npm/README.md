# uwu-image

Opens and makes `.uwu` images with WebAssembly. Works in browsers, web workers and Node.js 20 or newer.
It has no dependencies and needs no special server headers.

`uwu-image` is only a suggested name. The package has not been published, and nobody has checked whether the name is free.

```js
import { decode, decodeToBlob } from 'uwu-image';

// Show a picture
const file = await (await fetch('photo.uwu')).arrayBuffer();
img.src = URL.createObjectURL(await decodeToBlob(file));

// Or get the pixels
const result = await decode(file);
if (result.type === 'image') {
  ctx.putImageData(new ImageData(result.data, result.width, result.height), 0, 0);
} else {
  // result.data is the original .jpg file (the .uwu file was a packed JPEG)
}
```

- `decode(data, options)` gives RGBA bytes. Alpha is not premultiplied. A packed JPEG comes back as the original `.jpg` file.
- `decodeToBlob(data, options)` gives a PNG with exactly the same pixels, or the original JPEG. Colour profile and EXIF data are kept.
- `isUwu(data)` looks at the first 4 bytes.
- `getChunk(data, 'iccp' | 'exif' | 'xmp ')` gives stored metadata, or `null`.
- `configure({ wasmUrl })` tells where `uwu_decoder.wasm` is, if your bundler moved it.

**Limits.** Images above 64 million pixels are refused, and so are tiny files that claim to be larger than 16 million pixels.
For your own files use `{ trusted: true }` (up to 256 million pixels) or set `maxPixels`. WebAssembly memory ends at 2 GB, so very large images can still fail.

**Speed.** Large lossless pictures are decoded by up to 8 workers (`parts.js`), when the page may start workers. No special headers are needed.
Everything else uses one thread and blocks while it runs, so in a web page call the decoder from a worker.

## Making .uwu files

```js
import { encode } from 'uwu-image/encode';
const file = await encode(ctx.getImageData(0, 0, w, h), { quality: 12 }); // or { lossless: true }
```

The encoder is a separate file, so pages that only show images do not load it. It is much slower than the native program.
Use `speed: 'fast'` or `'realtime'` for large pictures.

## Build and test

Run `apps/web/build_wasm.ps1` (needs Emscripten), then `npm test` in this folder. The test compares the decoded sample files
with the same SHA-256 values that the native decoder must produce.

`examples/node.mjs` converts a file on the command line. `examples/browser.html` shows a file in a page.
