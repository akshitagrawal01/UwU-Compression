// node --test test.mjs     (after ../build_wasm.ps1; uses samples_uwu and apps/packaging/golden.json)
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readdirSync, readFileSync } from 'node:fs';
import test from 'node:test';
import { Worker as NodeWorker } from 'node:worker_threads';
import { inflateSync } from 'node:zlib';
import { decode, decodeFrames, decodeToBlob, isUwu } from './index.js';
import { encode } from './encode.js';
import { encodePng } from './png.js';

const root = new URL('../../../', import.meta.url);

function testImage(width, height, alpha) {
  const data = new Uint8ClampedArray(width * height * 4);
  for (let i = 0; i < width * height; i++) {
    const x = i % width, y = (i / width) | 0;
    data.set([x * 3 + (y % 5), y * 4, (x ^ y) * 2, alpha ? (x * 7 + y) & 255 : 255], i * 4);
  }
  return { width, height, data };
}

// Undoes encodePng (filter 1 only).
async function readPng(blob) {
  const bytes = Buffer.from(await blob.arrayBuffer());
  const idat = [];
  const names = [];
  for (let pos = 8; pos < bytes.length;) {
    const length = bytes.readUInt32BE(pos);
    const name = bytes.toString('latin1', pos + 4, pos + 8);
    names.push(name);
    if (name === 'IDAT') idat.push(bytes.subarray(pos + 8, pos + 8 + length));
    pos += length + 12;
  }
  const width = bytes.readUInt32BE(16), height = bytes.readUInt32BE(20), bpp = bytes[25] === 6 ? 4 : 3;
  const raw = inflateSync(Buffer.concat(idat));
  const rgba = new Uint8ClampedArray(width * height * 4).fill(255);
  for (let y = 0; y < height; y++) {
    const row = y * (1 + width * bpp);
    assert.equal(raw[row], 1);
    for (let x = 0; x < width; x++) {
      for (let c = 0; c < bpp; c++) {
        const left = x ? rgba[(y * width + x - 1) * 4 + c] : 0;
        rgba[(y * width + x) * 4 + c] = (raw[row + 1 + x * bpp + c] + left) & 255;
      }
    }
  }
  return { names, bpp, width, height, rgba };
}

test('sample files give the same pixels as the native decoder', async () => {
  const { samples } = JSON.parse(readFileSync(new URL('apps/packaging/golden.json', root), 'utf8'));
  assert.ok(Object.keys(samples).length > 0);
  for (const [name, { rgba8 }] of Object.entries(samples)) {
    const file = readFileSync(new URL(`samples_uwu/${name}`, root));
    const hash = createHash('sha256');
    const first = await decode(file, { trusted: true });
    if (first.type === 'jpeg') hash.update(first.data);
    else for await (const frame of decodeFrames(file, { trusted: true })) hash.update(frame.data);
    assert.equal(hash.digest('hex'), rgba8, name);
  }
});

test('lossless round trip with and without transparency', async () => {
  for (const alpha of [false, true]) {
    const image = testImage(83, 61, alpha);
    const file = await encode(image, { lossless: true });
    assert.ok(isUwu(file));
    const back = await decode(file);
    assert.deepEqual([back.width, back.height], [83, 61]);
    assert.deepEqual(back.data, image.data);
  }
});

test('large lossless pictures are decoded by workers', async () => {
  const width = 1500, height = 1200;
  const image = { width, height, data: new Uint8ClampedArray(width * height * 4) };
  for (let i = 0, r = 1; i < image.data.length; i++) {
    r = (r * 48271) % 2147483647;
    image.data[i] = i % 4 === 3 ? 255 : ((i >> 6) & 127) + (r & 31);
  }
  const file = await encode(image, { lossless: true });
  const expected = (await decode(file)).data; // Node.js has no Worker of its own
  assert.deepEqual(expected, image.data);
  let answers = 0;
  // The Worker of browsers, as far as index.js needs it.
  globalThis.Worker = class {
    constructor(url) {
      this.worker = new NodeWorker(`
        const { parentPort } = require('node:worker_threads');
        globalThis.self = globalThis;
        globalThis.postMessage = (data, list) => parentPort.postMessage(data, list);
        const loaded = import(${JSON.stringify(String(url))});
        parentPort.on('message', (data) => loaded.then(() => globalThis.onmessage({ data })));`, { eval: true });
      this.worker.on('message', (data) => { answers += data.rows ? 1 : 0; this.onmessage({ data }); });
      this.worker.on('error', (err) => this.onerror(err));
    }
    postMessage(data) { this.worker.postMessage(data); }
    terminate() { this.worker.terminate(); }
  };
  try {
    const [one, two] = await Promise.all([decode(file), decode(file)]);
    assert.ok(answers >= 4, `${answers} parts`);
    assert.deepEqual(one.data, image.data);
    assert.deepEqual(two.data, image.data);
    const damaged = file.slice();
    damaged[file.length >> 1] ^= 1;
    await assert.rejects(decode(damaged), /checksum/);
    globalThis.Worker = class { constructor() { throw new Error('Not allowed'); } };
    assert.deepEqual((await decode(file)).data, image.data);
  } finally {
    delete globalThis.Worker;
  }
});

test('lossy keeps alpha exact and colours close', async () => {
  const image = testImage(96, 64, true);
  for (const speed of ['default', 'fast', 'realtime']) {
    const back = await decode(await encode(image, { quality: 4, speed }));
    let error = 0;
    for (let i = 0; i < image.data.length; i++) {
      if (i % 4 === 3) assert.equal(back.data[i], image.data[i]);
      else error += (back.data[i] - image.data[i]) ** 2;
    }
    assert.ok(error / image.data.length < 60, `${speed}: ${error / image.data.length}`);
  }
});

test('PNG writer keeps every value', async () => {
  for (const alpha of [false, true]) {
    const image = testImage(301, 47, alpha);
    const png = await readPng(await encodePng([image], {
      width: 301, height: 47, icc: new Uint8Array(500), exif: new Uint8Array(9),
    }));
    assert.equal(png.bpp, alpha ? 4 : 3);
    assert.deepEqual(png.names.filter((n) => n !== 'IDAT'), ['IHDR', 'iCCP', 'eXIf', 'IEND']);
    assert.deepEqual(png.rgba, image.data);
  }
});

test('decodeToBlob gives PNG or JPEG', async () => {
  const types = new Set();
  for (const name of readdirSync(new URL('samples_uwu', root)).filter((n) => /jpe?g/.test(n))) {
    types.add((await decodeToBlob(readFileSync(new URL(`samples_uwu/${name}`, root)))).type);
  }
  assert.deepEqual([...types], ['image/jpeg']);
  assert.equal((await decodeToBlob(await encode(testImage(9, 9, true)))).type, 'image/png');
});

test('animated PNG', async () => {
  const frames = [1, 2, 3].map((k) => ({ data: testImage(50, 40, true).data.map((v) => v * k), duration: 200 }));
  const png = await readPng(await encodePng(frames, { width: 50, height: 40, frameCount: 3, loopCount: 0 }));
  // The data of a frame may be in several chunks.
  const names = png.names.filter((n, i) => n !== png.names[i - 1]);
  assert.deepEqual(names, ['IHDR', 'acTL', 'fcTL', 'IDAT', 'fcTL', 'fdAT', 'fcTL', 'fdAT', 'IEND']);
  assert.deepEqual(png.rgba, frames[0].data);
});

test('bad input is refused', async () => {
  await assert.rejects(decode(new Uint8Array(0)));
  await assert.rejects(decode(new TextEncoder().encode('GIF89a not a uwu file')));
  await assert.rejects(decode(new TextEncoder().encode('UWU1' + 'x'.repeat(60))));
  const bomb = Buffer.from(await encode(testImage(8, 8, false))); // now claims 8192 x 8192 in a few bytes
  bomb.writeUInt32LE(8192, 8);
  bomb.writeUInt32LE(8192, 12);
  await assert.rejects(decode(bomb));
  const small = await encode(testImage(40, 40, false), { lossless: true });
  await assert.rejects(decode(small, { maxPixels: 1000 }), /limit/i);
  for (let cut = 4; cut < small.length; cut += 97) await decode(small.subarray(0, cut)).catch(() => {});
  assert.deepEqual((await decode(small)).data, testImage(40, 40, false).data); // still works afterwards
});
