// Decodes one file at a time off the main thread. uwu/ is the npm package, added by apps/packaging/build_extension.py.
import { decodeToBlob } from './uwu/index.js';

self.onmessage = async ({ data: { id, buffer } }) => {
  try {
    self.postMessage({ id, blob: await decodeToBlob(buffer) });
  } catch (err) {
    self.postMessage({ id, error: err?.message || String(err) });
  }
};
