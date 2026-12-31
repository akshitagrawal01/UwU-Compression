// node examples/node.mjs photo.uwu photo.png      (.uwu to PNG, or to the original JPEG)
import { readFile, writeFile } from 'node:fs/promises';
import { decodeToBlob } from '../index.js';

const [input, output] = process.argv.slice(2);
if (!input || !output) {
  console.error('Usage: node node.mjs input.uwu output.png');
  process.exit(2);
}
const blob = await decodeToBlob(await readFile(input));
await writeFile(output, new Uint8Array(await blob.arrayBuffer()));
console.log(`${output}: ${blob.type}, ${blob.size} bytes`);
