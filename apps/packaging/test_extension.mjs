// Tests the built extension in a real browser with a new, empty profile. Needs Node.js 22+ and no packages.
//   node apps/packaging/test_extension.mjs chrome "C:/Program Files/Google/Chrome/Application/chrome.exe"
//   node apps/packaging/test_extension.mjs firefox /usr/bin/firefox
// First run apps/web/build_wasm.ps1 and apps/packaging/build_extension.py. Edge and Chromium also use "chrome".
import { spawn } from 'node:child_process';
import { mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { encode } from '../web/npm/encode.js';

const [kind, exe] = process.argv.slice(2);
if (!['chrome', 'firefox'].includes(kind) || !exe) {
  console.error('Usage: node test_extension.mjs chrome|firefox path-to-browser');
  process.exit(2);
}
const extension = path.join(path.dirname(fileURLToPath(import.meta.url)), '..', '..', 'release', `ext-${kind}`);
const profile = mkdtempSync(path.join(tmpdir(), 'uwu-ext-'));
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// ------------------------------------------------------------------ test files and pages

const W = 64, H = 48;
const pixels = new Uint8ClampedArray(W * H * 4);
for (let i = 0; i < W * H; i++) pixels.set([(i % W) * 4, ((i / W) | 0) * 5, 90, i % W < 32 ? 255 : (i % W) * 2], i * 4);
const alpha = await encode({ width: W, height: H, data: pixels }, { lossless: true });
const small = await encode({ width: 10, height: 10, data: new Uint8ClampedArray(400).fill(255) }, { lossless: true });
// Large enough to be decoded by several workers. Both sides use the same formula.
const LW = 1500, LH = 1200;
const largeValue = '(i) => i % 4 === 3 ? 255 : ((i >> 6) & 127) + ((Math.imul(i, 0x9E3779B1) >>> 13) & 31)';
const value = new Function(`return ${largeValue}`)();
const large = await encode({ width: LW, height: LH, data: Uint8ClampedArray.from({ length: LW * LH * 4 }, (_, i) => value(i)) },
  { lossless: true });
const damaged = alpha.slice(0, alpha.length >> 1);
const png = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==', 'base64');

const page = (body) => `<!doctype html><title>test</title><body>${body}`;
const routes = {
  '/': ['text/html', page(`
    <img id="plain" src="/a.uwu">
    <img id="noext" src="/no-extension">
    <img id="sets" srcset="/a.uwu 1x">
    <picture><source type="image/x-uwu" srcset="/small.uwu 10w, /a.uwu 64w"><img id="pic" alt="x"></picture>
    <picture><source type="image/x-uwu" srcset="/a.uwu"><img id="fallback" src="/ok.png"></picture>
    <img id="png" src="/ok.png">
    <img id="missing" src="/missing.png">
    <img id="damaged" src="/damaged.uwu">
    <img id="changes" src="/small.uwu">
    <img id="large" src="/large.uwu" style="width:60px">
    <div style="height:6000px"></div><img id="far" src="/a.uwu?far">`)],
  '/csp': ['text/html', page('<img id="plain" class="c" src="/a.uwu">'),
    { 'Content-Security-Policy': "img-src 'self'; script-src 'none'; frame-src 'none'; worker-src 'none'" }],
  '/a.uwu': ['image/x-uwu', alpha],
  '/small.uwu': ['image/x-uwu', small],
  '/large.uwu': ['image/x-uwu', large],
  '/damaged.uwu': ['image/x-uwu', damaged],
  '/no-extension': ['application/octet-stream', alpha],
  '/ok.png': ['image/png', png],
};
let farRequests = 0;
const server = createServer((req, res) => {
  farRequests += req.url === '/a.uwu?far';
  const route = routes[req.url.split('?')[0]];
  if (!route) return res.writeHead(404).end();
  res.writeHead(200, { 'content-type': route[0], ...route[2] }).end(route[1]);
});
await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
const other = createServer((req, res) => res.writeHead(200, { 'content-type': 'image/x-uwu' }).end(alpha)); // no CORS
await new Promise((resolve) => other.listen(0, '127.0.0.1', resolve));
const site = `http://127.0.0.1:${server.address().port}`;

// ------------------------------------------------------------------ browser control

function rpc(write) {
  let id = 0;
  const waiting = new Map();
  return {
    send: (method, params = {}, extra = {}) => new Promise((resolve, reject) => {
      waiting.set(++id, { resolve, reject, method });
      write(JSON.stringify({ id, method, params, ...extra }));
    }),
    receive(text) {
      const msg = JSON.parse(text);
      const w = waiting.get(msg.id);
      waiting.delete(msg.id);
      if (msg.error) w?.reject(new Error(`${w.method}: ${JSON.stringify(msg.error)} ${msg.message ?? ''}`));
      else w?.resolve(msg.result);
    },
  };
}

async function startChrome() {
  const child = spawn(exe, ['--headless=new', '--remote-debugging-pipe', '--enable-unsafe-extension-debugging',
    '--no-first-run', '--no-default-browser-check', '--disable-sync', '--disable-background-networking',
    ...(process.env.CI ? ['--no-sandbox'] : []), `--user-data-dir=${profile}`, 'about:blank'],
  { stdio: ['ignore', 'ignore', 'ignore', 'pipe', 'pipe'] });
  const cdp = rpc((text) => child.stdio[3].write(`${text}\0`));
  let buffer = '';
  child.stdio[4].setEncoding('utf8').on('data', (data) => {
    buffer += data;
    const parts = buffer.split('\0');
    buffer = parts.pop();
    parts.forEach(cdp.receive);
  });
  const { id } = await cdp.send('Extensions.loadUnpacked', { path: extension });
  const { targetId } = await cdp.send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await cdp.send('Target.attachToTarget', { targetId, flatten: true });
  const send = (method, params) => cdp.send(method, params, { sessionId });
  return {
    child,
    viewer: `chrome-extension://${id}/viewer.html`,
    open: (url) => send('Page.navigate', { url }),
    async evaluate(expression) {
      const r = await send('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
      if (r.exceptionDetails) throw new Error(r.exceptionDetails.exception?.description ?? r.exceptionDetails.text);
      return r.result.value;
    },
    close: () => cdp.send('Browser.close'),
  };
}

async function startFirefox() {
  const uuid = '3f7c1b52-6a0e-4c55-9d0b-1c1f5e6a7b80';
  writeFileSync(path.join(profile, 'user.js'), [
    `user_pref("extensions.webextensions.uuids", ${JSON.stringify(JSON.stringify({ 'uwu-viewer@local': uuid }))});`,
    'user_pref("browser.shell.checkDefaultBrowser", false);',
    'user_pref("datareporting.policy.dataSubmissionEnabled", false);',
    'user_pref("app.update.enabled", false);',
  ].join('\n'));
  const child = spawn(exe, ['--headless', '--no-remote', '--profile', profile, '--remote-debugging-port=0',
    'about:blank'],
    { stdio: ['ignore', 'pipe', 'pipe'], env: { ...process.env, MOZ_REMOTE_ALLOW_SYSTEM_ACCESS: '1' } });
  const address = await new Promise((resolve, reject) => {
    let text = '';
    child.stderr.setEncoding('utf8').on('data', (data) => {
      text += data;
      const m = text.match(/WebDriver BiDi listening on (ws:\S+)/);
      if (m) resolve(m[1]);
    });
    child.on('exit', () => reject(new Error(`Firefox ended: ${text}`)));
  });
  const socket = new WebSocket(`${address}/session`);
  await new Promise((resolve, reject) => { socket.onopen = resolve; socket.onerror = reject; });
  const bidi = rpc((text) => socket.send(text));
  socket.onmessage = ({ data }) => bidi.receive(data);
  await bidi.send('session.new', { capabilities: {} });
  await bidi.send('webExtension.install', { extensionData: { type: 'path', path: extension } });
  const context = (await bidi.send('browsingContext.getTree')).contexts[0].context;
  return {
    child,
    viewer: `moz-extension://${uuid}/viewer.html`,
    open: (url) => bidi.send('browsingContext.navigate', { context, url, wait: 'complete' }),
    async evaluate(expression) {
      const r = await bidi.send('script.evaluate', {
        expression: `Promise.resolve(${expression}).then(JSON.stringify)`, awaitPromise: true, target: { context },
      });
      if (r.type === 'exception') throw new Error(r.exceptionDetails.text);
      return r.result.value === undefined ? undefined : JSON.parse(r.result.value);
    },
    close: () => bidi.send('browser.close'),
  };
}

// ------------------------------------------------------------------ checks

let failed = 0;
function check(name, ok, detail = '') {
  failed += !ok;
  console.log(`  [${ok ? 'PASS' : 'FAIL'}] ${name}${ok ? '' : `: ${JSON.stringify(detail)}`}`);
}

async function until(expression, seconds = 40) {
  let value;
  for (const end = Date.now() + seconds * 1000; Date.now() < end; await sleep(200)) {
    value = await browser.evaluate(expression).catch(() => undefined);
    if (value) return value;
  }
  return value;
}

const state = (id) => `document.getElementById('${id}').getAttribute('data-uwu-state')`;
const ended = (id) => `/done|error/.test(${state(id)}) && [${state(id)}, document.getElementById('${id}').naturalWidth]`;
// Alpha must be exact. Colours are compared only where the pixel is opaque, since the canvas used for reading rounds them.
const readPixels = (selector) => `(() => {
  const el = document.querySelector('${selector}');
  const c = document.createElement('canvas'); c.width = ${W}; c.height = ${H};
  const g = c.getContext('2d'); g.drawImage(el, 0, 0);
  return [...g.getImageData(0, 0, ${W}, ${H}).data];
})()`;
const samePixels = (got) => Array.isArray(got) && got.length === pixels.length
  && got.every((v, i) => (i % 4 === 3 || pixels[i | 3] === 255 ? v === pixels[i] : true));

const timer = setTimeout(() => {
  console.log('TIMEOUT');
  browser?.child.kill();
  process.exit(1);
}, 240000);
let browser;
try {
  browser = await (kind === 'chrome' ? startChrome() : startFirefox());
  console.log(await browser.evaluate('navigator.userAgent'));

  await browser.open(`${site}/`);
  for (const [id, width] of [['plain', W], ['noext', W], ['sets', W], ['pic', W]]) {
    const got = await until(ended(id));
    check(`${id} is shown`, got && got[0] === 'done' && got[1] === width, got);
  }
  check('pixels and transparency are exact', samePixels(await browser.evaluate(readPixels('#plain'))));
  const big = await until(ended('large'));
  check('large image is shown', big && big[0] === 'done' && big[1] === LW, big);
  check('its pixels are exact', await browser.evaluate(`(() => {
    const c = document.createElement('canvas'); c.width = ${LW}; c.height = ${LH};
    const g = c.getContext('2d'); g.drawImage(document.getElementById('large'), 0, 0);
    const value = ${largeValue};
    return g.getImageData(0, 0, ${LW}, ${LH}).data.every((v, i) => v === value(i));
  })()`));
  const bad = await until(ended('damaged'));
  check('damaged file gives an error', bad && bad[0] === 'error', bad);
  await until(ended('changes'));
  await browser.evaluate("void (document.getElementById('changes').src = '/a.uwu')");
  const changed = await until(`document.getElementById('changes').naturalWidth === ${W}`);
  check('image that the page changes later', changed, changed);
  await browser.evaluate("void document.body.prepend(Object.assign(new Image(), { id: 'late', src: '/a.uwu' }))");
  const late = await until(ended('late'));
  check('image added later', late && late[0] === 'done', late);
  await browser.evaluate(`void document.body.prepend(Object.assign(new Image(), { id: 'foreign', src: 'http://127.0.0.1:${other.address().port}/x.uwu' }))`);
  const foreign = await until(ended('foreign'));
  check('image of another site without CORS is refused', foreign && foreign[0] === 'error', foreign);
  const untouched = await browser.evaluate(`[${['png', 'fallback', 'missing'].map(state)}]`);
  check('other images are left alone', untouched.every((v) => v === null), untouched);
  const before = await browser.evaluate(state('far'));
  await browser.evaluate("void document.getElementById('far').scrollIntoView()");
  const far = await until(ended('far'));
  check('far image waits until it comes near', before === null && far && far[0] === 'done', [before, far, farRequests]);

  await browser.open(`${site}/csp`);
  const strict = await until(ended('plain'));
  check('page with a strict content policy', strict && strict[0] === 'done' && strict[1] === W, strict);

  await browser.open(browser.viewer);
  await until("document.readyState === 'complete'");
  await browser.evaluate(`void (() => {
    const chosen = new DataTransfer();
    chosen.items.add(new File([new Uint8Array([${alpha}])], 'my picture.uwu'));
    const input = document.getElementById('file');
    input.files = chosen.files;
    input.dispatchEvent(new Event('change', { bubbles: true }));
  })()`);
  check('viewer page', await until(`document.getElementById('info').textContent === 'my picture.uwu: ${W} x ${H}'`),
    await browser.evaluate("document.getElementById('info').textContent"));
  const saved = await browser.evaluate("document.getElementById('save').download");
  check('viewer offers a PNG', saved === 'my picture.png', saved);
} catch (err) {
  failed++;
  console.log(err);
} finally {
  clearTimeout(timer);
  await Promise.race([browser?.close().catch(() => {}), sleep(5000)]);
  await sleep(1500);
  browser?.child.kill();
  server.close();
  other.close();
  try { rmSync(profile, { recursive: true, force: true, maxRetries: 10, retryDelay: 300 }); } catch { /* still in use */ }
}
console.log(failed ? `${failed} failed` : 'All passed');
process.exit(failed ? 1 : 0);
