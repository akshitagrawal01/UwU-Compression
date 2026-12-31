// Small PNG writer. It keeps every RGBA value exactly; a canvas would change the colours of
// half-transparent pixels, and some privacy settings make canvas output deliberately wrong.

const CRC_TABLE = new Uint32Array(256);
for (let n = 0; n < 256; n++) {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  CRC_TABLE[n] = c >>> 0;
}

function chunk(type, data) {
  const out = new Uint8Array(data.length + 12);
  const view = new DataView(out.buffer);
  view.setUint32(0, data.length);
  for (let i = 0; i < 4; i++) out[4 + i] = type.charCodeAt(i);
  out.set(data, 8);
  let c = 0xffffffff;
  for (let i = 4; i < data.length + 8; i++) c = CRC_TABLE[(c ^ out[i]) & 255] ^ (c >>> 8);
  view.setUint32(data.length + 8, (c ^ 0xffffffff) >>> 0);
  return out;
}

// feed(writer) writes the uncompressed bytes; returns the zlib stream as a list of byte arrays.
async function deflate(feed) {
  const cs = new CompressionStream('deflate');
  const writer = cs.writable.getWriter();
  const parts = [];
  const reading = (async () => {
    const reader = cs.readable.getReader();
    for (;;) {
      const { value, done } = await reader.read();
      if (done) return;
      parts.push(value);
    }
  })();
  await feed(writer);
  await writer.close();
  await reading;
  return parts;
}

function filterRows(rgba, width, y0, rows, bpp) {
  const buf = new Uint8Array(rows * (1 + width * bpp));
  let d = 0;
  let s = y0 * width * 4;
  for (let y = 0; y < rows; y++) {
    buf[d++] = 1; // "Sub" filter: store the difference to the pixel on the left
    let r = 0, g = 0, b = 0, a = 0;
    for (let x = 0; x < width; x++, s += 4) {
      buf[d++] = rgba[s] - r; r = rgba[s];
      buf[d++] = rgba[s + 1] - g; g = rgba[s + 1];
      buf[d++] = rgba[s + 2] - b; b = rgba[s + 2];
      if (bpp === 4) { buf[d++] = rgba[s + 3] - a; a = rgba[s + 3]; }
    }
  }
  return buf;
}

function numbers(length, fill) {
  const data = new Uint8Array(length);
  fill(new DataView(data.buffer));
  return data;
}

/**
 * Frames { data: RGBA, duration } to a PNG blob; an animated PNG if frameCount is above 1.
 * A still picture is stored without alpha when every pixel is opaque. icc and exif are optional raw profiles.
 */
export async function encodePng(frames, { width, height, frameCount = 1, loopCount = 0, icc, exif }) {
  const parts = [new Uint8Array([137, 80, 78, 71, 13, 10, 26, 10])];
  let bpp = 0;
  let sequence = 0;
  for await (const { data: rgba, duration } of frames) {
    const first = bpp === 0;
    if (first) {
      bpp = 4;
      if (frameCount === 1) {
        bpp = 3;
        for (let i = 3; i < rgba.length; i += 4) if (rgba[i] !== 255) { bpp = 4; break; }
      }
      parts.push(chunk('IHDR', numbers(13, (v) => {
        v.setUint32(0, width);
        v.setUint32(4, height);
        v.setUint8(8, 8);
        v.setUint8(9, bpp === 4 ? 6 : 2);
      })));
      if (icc?.length) {
        const name = new Uint8Array([73, 67, 67, 0, 0]); // "ICC", end of name, method 0
        parts.push(chunk('iCCP', await new Blob([name, ...await deflate((w) => w.write(icc))]).arrayBuffer().then((b) => new Uint8Array(b))));
      }
      if (exif?.length) parts.push(chunk('eXIf', exif));
      if (frameCount > 1) {
        parts.push(chunk('acTL', numbers(8, (v) => { v.setUint32(0, frameCount); v.setUint32(4, loopCount); })));
      }
    }
    if (frameCount > 1) {
      parts.push(chunk('fcTL', numbers(26, (v) => {
        v.setUint32(0, sequence++);
        v.setUint32(4, width);
        v.setUint32(8, height);
        v.setUint16(20, Math.min(duration, 65535));
        v.setUint16(22, 1000);
      })));
    }
    const batch = Math.max(1, Math.floor((1 << 20) / (1 + width * bpp)));
    const packed = await deflate(async (writer) => {
      for (let y = 0; y < height; y += batch) {
        await writer.write(filterRows(rgba, width, y, Math.min(batch, height - y), bpp));
      }
    });
    for (const p of packed) {
      if (first) {
        parts.push(chunk('IDAT', p));
      } else {
        const body = numbers(p.length + 4, (v) => v.setUint32(0, sequence++));
        body.set(p, 4);
        parts.push(chunk('fdAT', body));
      }
    }
  }
  parts.push(chunk('IEND', new Uint8Array(0)));
  return new Blob(parts, { type: 'image/png' });
}
