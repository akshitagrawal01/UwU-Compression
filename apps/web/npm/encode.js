// Optional encoder for .uwu images. A separate WebAssembly file, so that pages which only show images stay small.
// It uses one thread and blocks while it runs: call it from a worker in web pages.
import createModule from './dist/uwu_encoder.js';

let modulePromise = null;
const SPEEDS = { default: 0, fast: 1, realtime: 2 };

/** RGBA pixels to a .uwu file. */
export async function encode({ width, height, data }, { lossless = false, quality = 12, speed = 'default' } = {}) {
  if (!Number.isInteger(width) || !Number.isInteger(height) || width < 1 || height < 1 || width > 65535 || height > 65535) {
    throw new RangeError('width and height must be 1 to 65535');
  }
  if (data.length !== width * height * 4) throw new RangeError('data must hold width * height * 4 bytes (RGBA)');
  if (!(quality > 0 && quality <= 1000)) throw new RangeError('quality must be above 0 and at most 1000');
  if (!Object.hasOwn(SPEEDS, speed)) throw new RangeError('speed must be default, fast or realtime');

  modulePromise ??= createModule();
  let M;
  try {
    M = await modulePromise;
  } catch (err) {
    modulePromise = null;
    throw err;
  }
  const inPtr = M._wasm_alloc(data.length);
  const outPtr = M._wasm_alloc(8);
  let filePtr = 0;
  try {
    if (!inPtr || !outPtr) throw new Error('Out of memory');
    M.HEAPU8.set(data, inPtr);
    if (M._wasm_encode(inPtr, width, height, lossless ? 1 : 0, quality, SPEEDS[speed], outPtr) !== 0) {
      throw new Error(M.UTF8ToString(M._wasm_last_error()) || 'Encoding failed');
    }
    filePtr = M.HEAPU32[outPtr >> 2];
    return M.HEAPU8.slice(filePtr, filePtr + M.HEAPU32[(outPtr >> 2) + 1]);
  } finally {
    M._wasm_free(filePtr);
    M._wasm_free(inPtr);
    M._wasm_free(outPtr);
  }
}
