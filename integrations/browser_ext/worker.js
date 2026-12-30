// Decodes one file at a time off the main thread. uwu/ is a copy of the npm package (wasm/build_wasm.ps1).
import { decodeToBlob } from './uwu/index.js';

self.onmessage = async ({ data: { id, buffer } }) => {
  try {
    self.postMessage({ id, blob: await decodeToBlob(buffer) });
  } catch (err) {
    self.postMessage({ id, error: err?.message || String(err) });
  }
};
