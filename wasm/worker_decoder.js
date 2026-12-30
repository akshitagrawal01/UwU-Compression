// Example worker: decodes .uwu files off the main thread with the npm package files.
//   const worker = new Worker('worker_decoder.js', { type: 'module' });
//   worker.postMessage({ id: 1, buffer }, [buffer]);
//   worker.onmessage = ({ data }) => data.error ? ... : new ImageData(data.data, data.width, data.height);
// For a packed JPEG the answer is { id, type: 'jpeg', data } with the original .jpg file.
import { decode } from './npm/index.js';

self.onmessage = async ({ data: { id, buffer } }) => {
  try {
    const result = await decode(buffer);
    self.postMessage({ id, ...result }, [result.data.buffer]);
  } catch (err) {
    self.postMessage({ id, error: err.message || String(err) });
  }
};
