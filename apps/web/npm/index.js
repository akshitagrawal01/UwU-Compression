// Decoder for .uwu images. Runs in browsers, workers and Node.js 20+.
import createModule from './dist/uwu_decoder.js';
import { encodePng } from './png.js';

const SIGNATURE = 'UWU1';  // every .uwu file starts with it
const FIELDS = 8;            // numbers per picture, see put() in codec_wasm.cpp
const HAS_ICC = 2, HAS_EXIF = 4, IS_JPEG = 256; // flags of cpp/uwu_any.h
const MAX_WORKERS = 8;
const MIN_WORKER_BYTES = 300000; // starting workers takes longer than decoding a small file
const MAX_ANIMATION_PIXELS = 1e9; // all frames together; longer animations are shown as a still picture

let modulePromise = null;
let moduleOptions = {};

/** Optional: set where uwu_decoder.wasm is, or pass its bytes as wasmBinary. Call it before the first decode. */
export function configure(options) {
  moduleOptions = { ...options };
  modulePromise = null;
}

function getModule() {
  if (!modulePromise) {
    const { wasmUrl, wasmBinary } = moduleOptions;
    const args = {};
    if (wasmUrl) args.locateFile = () => String(wasmUrl);
    if (wasmBinary) args.wasmBinary = wasmBinary;
    modulePromise = createModule(args);
    modulePromise.catch(() => { modulePromise = null; });
  }
  return modulePromise;
}

function toBytes(data) {
  if (data instanceof Uint8Array) return data;
  if (ArrayBuffer.isView(data)) return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  return new Uint8Array(data);
}

/** True if the data starts like a .uwu file (only the first 4 bytes are needed). */
export function isUwu(data) {
  return String.fromCharCode(...toBytes(data).subarray(0, 4)) === SIGNATURE;
}

const lastError = (M) => new Error(M.UTF8ToString(M._wasm_last_error()) || 'Decoding failed');

// Copies the file into WebAssembly memory, runs use(M, filePtr, length, outPtr) and frees everything again.
async function withFile(bytes, use) {
  const M = await getModule();
  const filePtr = M._wasm_alloc(bytes.length);
  const outPtr = M._wasm_alloc(FIELDS * 4);
  try {
    if (!filePtr || !outPtr) throw new Error('Out of memory');
    M.HEAPU8.set(bytes, filePtr);
    return use(M, filePtr, bytes.length, outPtr);
  } finally {
    M._wasm_free(filePtr);
    M._wasm_free(outPtr);
  }
}

// HEAPU8 and HEAPU32 must be read again after every call: growing memory replaces them.
function takePicture(M, outPtr) {
  const [width, height, ptr, size, flags, frameCount, loopCount, duration] =
    M.HEAPU32.slice(outPtr >> 2, (outPtr >> 2) + FIELDS);
  try {
    const data = M.HEAPU8.slice(ptr, ptr + size);
    if (flags & IS_JPEG) return { picture: { type: 'jpeg', data }, flags };
    return {
      picture: {
        type: 'image', width, height, data: new Uint8ClampedArray(data.buffer), frameCount, loopCount,
        duration: frameCount > 1 ? duration || 100 : 0,
      },
      flags,
    };
  } finally {
    M._wasm_free(ptr);
  }
}

// Large lossless pictures come in parts that do not need each other. Each worker (parts.js) decodes one after the
// other. Returns null when the picture has to be decoded here: one part, no workers, or a worker failed.
async function decodeInWorkers(bytes, maxPixels, trusted) {
  const cores = Math.min(globalThis.navigator?.hardwareConcurrency || 1, MAX_WORKERS);
  if (cores < 2) return null;
  const { count, width, height, flags } = await withFile(bytes, (M, file, length, out) => {
    const n = M._wasm_parts(file, length, maxPixels, trusted ? 1 : 0, out);
    if (n < 0) throw lastError(M);
    const info = M.HEAPU32.slice(out >> 2, (out >> 2) + FIELDS);
    return { count: n, width: info[0], height: info[1], flags: info[4] };
  });
  if (count < 2) return null;

  const workers = [];
  try {
    const data = new Uint8ClampedArray(width * height * 4);
    let next = 0, left = count;
    await new Promise((resolve, reject) => {
      for (let i = Math.min(cores, count); i > 0; i--) {
        const worker = new Worker(new URL('./parts.js', import.meta.url), { type: 'module' });
        workers.push(worker);
        worker.onerror = reject;
        worker.onmessage = ({ data: { ready, error, y, rows } }) => {
          if (error) return reject(new Error(error));
          if (!ready) {
            data.set(rows, y * width * 4);
            if (--left === 0) return resolve();
          }
          if (next < count) worker.postMessage({ part: next++ });
          else worker.terminate();
        };
        worker.postMessage({ options: moduleOptions, bytes });
      }
    });
    return { picture: { type: 'image', width, height, data, frameCount: 1, loopCount: 0, duration: 0 }, flags };
  } catch {
    return null;
  } finally {
    for (const worker of workers) worker.terminate();
  }
}

let lastInWorkers = Promise.resolve(); // one picture at a time, it uses all cores

async function decodeFirst(bytes, { maxPixels = 0, trusted = false } = {}) {
  if (typeof Worker !== 'undefined' && bytes.length >= MIN_WORKER_BYTES) {
    const turn = lastInWorkers.then(() => decodeInWorkers(bytes, maxPixels, trusted));
    lastInWorkers = turn.catch(() => {});
    const result = await turn;
    if (result) return result;
  }
  return withFile(bytes, (M, file, length, out) => {
    if (M._wasm_decode(file, length, maxPixels, trusted ? 1 : 0, out) !== 0) throw lastError(M);
    return takePicture(M, out);
  });
}

/**
 * Decodes a file (the first frame of an animation). Returns
 * { type: 'image', width, height, data, frameCount, loopCount, duration } with RGBA bytes (alpha not premultiplied),
 * or { type: 'jpeg', data } with the original .jpg file if the .uwu file is a packed JPEG.
 */
export async function decode(input, options) {
  return (await decodeFirst(toBytes(input), options)).picture;
}

/** All frames, one after the other: for await (const frame of decodeFrames(file)) ... */
export async function* decodeFrames(input, { maxPixels = 0, trusted = false } = {}) {
  const M = await getModule();
  // The handle keeps its own copy of the file.
  const handle = await withFile(toBytes(input), (_, file, length) => {
    const h = M._wasm_anim_open(file, length, maxPixels, trusted ? 1 : 0);
    if (!h) throw lastError(M);
    return h;
  });
  const out = M._wasm_alloc(FIELDS * 4);
  try {
    if (!out) throw new Error('Out of memory');
    for (;;) {
      const rc = M._wasm_anim_next(handle, out);
      if (rc === 1) return;
      if (rc !== 0) throw lastError(M);
      yield takePicture(M, out).picture;
    }
  } finally {
    M._wasm_free(out);
    M._wasm_anim_close(handle);
  }
}

/** Stored metadata ('iccp', 'exif' or 'xmp '), or null. */
export async function getChunk(input, name) {
  if (!/^[\x20-\x7e]{4}$/.test(name)) throw new RangeError('A chunk name has 4 characters');
  return withFile(toBytes(input), (M, file, length, out) => {
    for (let i = 0; i < 4; i++) M.HEAPU8[out + 16 + i] = name.charCodeAt(i);
    if (M._wasm_chunk(file, length, out + 16, out) !== 0) throw lastError(M);
    const [ptr, size] = M.HEAPU32.slice(out >> 2, (out >> 2) + 2);
    if (!ptr) return null;
    const data = M.HEAPU8.slice(ptr, ptr + size);
    M._wasm_free(ptr);
    return data;
  });
}

/**
 * Decodes to a file that browsers can show: a PNG (exact pixels, colour profile kept; an animated PNG for
 * animations) or the original JPEG.
 */
export async function decodeToBlob(input, options) {
  const bytes = toBytes(input);
  const { picture, flags } = await decodeFirst(bytes, options);
  if (picture.type === 'jpeg') return new Blob([picture.data], { type: 'image/jpeg' });
  const { width, height, frameCount } = picture;
  const animated = frameCount > 1 && width * height * frameCount <= MAX_ANIMATION_PIXELS;
  return encodePng(animated ? decodeFrames(bytes, options) : [picture], {
    width,
    height,
    frameCount: animated ? frameCount : 1,
    loopCount: picture.loopCount,
    icc: flags & HAS_ICC ? await getChunk(bytes, 'iccp') : null,
    exif: flags & HAS_EXIF ? await getChunk(bytes, 'exif') : null,
  });
}
