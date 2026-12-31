# WebAssembly

`build_wasm.ps1` builds the codec for browsers and Node.js with [Emscripten](https://emscripten.org). It runs in Windows PowerShell and in `pwsh` on Linux and macOS:

```powershell
powershell -ExecutionPolicy Bypass -File wasm\build_wasm.ps1
```

The result is the npm package in [`npm/`](npm/README.md): a decoder, and a separate encoder. The decoder is also copied into the [browser extension](../integrations/browser_ext/README.md).
The build uses SIMD and one thread, so pages need no COOP/COEP headers. For large lossless pictures the package starts several workers, each with its own copy of the decoder.

- `codec_wasm.cpp`: the functions that JavaScript calls
- `npm/`: the package with types, examples and tests (`npm test`). Not published
- `worker_decoder.js`: example of a worker that decodes off the main thread
