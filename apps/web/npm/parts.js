// Worker of index.js: decodes parts of one picture.
// { options, bytes } first, answered by { ready }; then { part }, answered by { y, rows }. { error } if it fails.
import createModule from './dist/uwu_decoder.js';

let M, file, length, out;

async function start({ wasmUrl, wasmBinary }, bytes) {
  const args = {};
  if (wasmUrl) args.locateFile = () => String(wasmUrl);
  if (wasmBinary) args.wasmBinary = wasmBinary;
  M = await createModule(args);
  length = bytes.length;
  file = M._wasm_alloc(length);
  out = M._wasm_alloc(32);
  if (!file || !out) throw new Error('Out of memory');
  M.HEAPU8.set(bytes, file);
}

function decodePart(part) {
  const y = M._wasm_decode_part(file, length, part, out);
  if (y < 0) throw new Error(M.UTF8ToString(M._wasm_last_error()));
  const [, , ptr, size] = M.HEAPU32.slice(out >> 2, (out >> 2) + 4);
  const rows = M.HEAPU8.slice(ptr, ptr + size);
  M._wasm_free(ptr);
  return { y, rows };
}

self.onmessage = async ({ data }) => {
  try {
    if (data.bytes) {
      await start(data.options, data.bytes);
      self.postMessage({ ready: true });
    } else {
      const result = decodePart(data.part);
      self.postMessage(result, [result.rows.buffer]);
    }
  } catch (err) {
    self.postMessage({ error: err?.message || String(err) });
  }
};
