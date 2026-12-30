// Shows .uwu images on web pages: <img src>, srcset, <picture>, and images added or changed later.
// The bytes are decoded in decoder.html -> worker.js.
//
// Files are fetched with the rights of the page, not of the extension. An image from another site therefore
// needs CORS headers. This is on purpose: the page can read the decoded picture, so the extension must not
// hand it anything that the page could not have loaded itself.

(() => {
  'use strict';
  if (!(document instanceof HTMLDocument)) return;

  const STATE = 'data-uwu-state';                  // loading, done or error
  const MAX_FILE_BYTES = 256 * 1024 * 1024;        // larger files are not downloaded
  const MAX_PARALLEL = 2;                          // files held in memory at the same time
  const SIGNATURE = 'UWU1';                        // first 4 bytes of every .uwu file
  const extApi = globalThis.browser ?? globalThis.chrome;

  // ---------------------------------------------------------------- decoder

  let portPromise = null;
  let nextId = 1;
  const pending = new Map();

  function getPort() {
    portPromise ??= new Promise((resolve, reject) => {
      const frame = document.createElement('iframe');
      frame.style.cssText = 'display:none !important';
      frame.setAttribute('aria-hidden', 'true');
      const url = extApi.runtime.getURL('decoder.html');
      const timer = setTimeout(() => {
        frame.remove();
        portPromise = null;
        reject(new Error('The decoder did not start'));
      }, 15000);
      frame.onload = () => {
        frame.onload = null;
        const { port1, port2 } = new MessageChannel();
        port1.onmessage = ({ data }) => {
          if (data.ready) {
            clearTimeout(timer);
            resolve(port1);
            return;
          }
          const entry = pending.get(data.id);
          pending.delete(data.id);
          if (data.error) entry?.reject(Object.assign(new Error(data.error), { isUwu: true }));
          else entry?.resolve(data.blob);
        };
        frame.contentWindow.postMessage('uwu-decoder-port', new URL(url).origin, [port2]);
      };
      frame.src = url;
      document.documentElement.appendChild(frame);
    });
    return portPromise;
  }

  async function decode(buffer) {
    const port = await getPort();
    return new Promise((resolve, reject) => {
      const id = nextId++;
      pending.set(id, { resolve, reject });
      port.postMessage({ id, buffer }, [buffer]);
    });
  }

  // ---------------------------------------------------------------- download

  function isUwuUrl(url) {
    try {
      const u = new URL(url, document.baseURI);
      return /^(https?|file):$/.test(u.protocol) && /\.uwu$/i.test(u.pathname);
    } catch {
      return false;
    }
  }

  // Returns the file, or null if the first bytes show that it is something else. Then the rest is not downloaded.
  async function download(url) {
    const resp = await fetch(url);
    if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
    if (Number(resp.headers.get('content-length')) > MAX_FILE_BYTES) throw new Error('File too large');
    const reader = resp.body.getReader();
    const parts = [];
    let size = 0;
    let checked = false;
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      parts.push(value);
      size += value.length;
      if (!checked && size >= 4) {
        checked = true;
        const head = new Uint8Array(await new Blob(parts).slice(0, 4).arrayBuffer());
        if (String.fromCharCode(...head) !== SIGNATURE) {
          reader.cancel();
          return null;
        }
      }
      if (size > MAX_FILE_BYTES) {
        reader.cancel();
        throw new Error('File too large');
      }
    }
    return checked ? new Blob(parts).arrayBuffer() : null;
  }

  let running = 0;
  const queue = [];

  async function fetchAndDecode(url) {
    if (running >= MAX_PARALLEL) await new Promise((resolve) => queue.push(resolve));
    else running++;
    try {
      const buffer = await download(url);
      return buffer && await decode(buffer);
    } finally {
      if (queue.length) queue.shift()(); // hand this place to the next one
      else running--;
    }
  }

  // ---------------------------------------------------------------- choosing the file

  // Browsers skip <source type="image/x-uwu">, so its srcset has to be read here.
  function pickFromSrcset(srcset, img) {
    const list = [];
    for (const m of srcset.matchAll(/([^\s,]\S*[^\s,])(?:\s+([\d.]+)([wx]))?\s*(?:,|$)/g)) {
      list.push({ url: m[1], size: Number(m[2] || 1), unit: m[3] || 'x' });
    }
    if (!list.length) return null;
    list.sort((a, b) => a.size - b.size);
    const dpr = window.devicePixelRatio || 1;
    const need = list[0].unit === 'w' ? (img.parentElement?.clientWidth || window.innerWidth) * dpr : dpr;
    return (list.find((c) => c.size >= need) || list[list.length - 1]).url;
  }

  function uwuUrlOf(img) {
    if (isUwuUrl(img.currentSrc)) return img.currentSrc;
    if (img.parentElement?.tagName === 'PICTURE') {
      for (const source of img.parentElement.querySelectorAll('source')) {
        if (source.media && !window.matchMedia(source.media).matches) continue;
        const url = pickFromSrcset(source.srcset, img);
        if (url && (source.type.toLowerCase() === 'image/x-uwu' || isUwuUrl(url))) return url;
      }
    }
    return isUwuUrl(img.src) ? img.src : null;
  }

  // ---------------------------------------------------------------- showing the picture

  const blobUrls = new Map(); // img -> blob: address that we made for it

  function forget(img) {
    const url = blobUrls.get(img);
    if (url) URL.revokeObjectURL(url);
    blobUrls.delete(img);
    img.removeAttribute(STATE);
  }

  async function show(img, blob) {
    const url = URL.createObjectURL(blob);
    blobUrls.set(img, url);
    const loaded = new Promise((resolve) => {
      img.addEventListener('load', () => resolve(true), { once: true });
      img.addEventListener('error', () => resolve(false), { once: true });
    });
    if (img.parentElement?.tagName === 'PICTURE') {
      for (const source of img.parentElement.querySelectorAll('source')) source.removeAttribute('srcset');
    }
    img.loading = 'eager';
    img.removeAttribute('srcset');
    img.src = url;
    if (!await loaded) throw Object.assign(new Error('The browser refused the decoded picture'), { isUwu: true });
  }

  async function processImage(img, url) {
    if (img.hasAttribute(STATE)) return;
    img.setAttribute(STATE, 'loading');
    try {
      const blob = await fetchAndDecode(url);
      if (img.getAttribute(STATE) !== 'loading') return; // the page changed the image meanwhile
      if (!blob) { // some other kind of file
        img.removeAttribute(STATE);
        return;
      }
      await show(img, blob);
      img.setAttribute(STATE, 'done');
    } catch (err) {
      if (!err.isUwu && !isUwuUrl(url)) { // an ordinary broken image
        img.removeAttribute(STATE);
        return;
      }
      img.setAttribute(STATE, 'error');
      img.title ||= `Could not show this .uwu image: ${err.message}`;
      console.warn('[UwU]', url, err);
    }
  }

  // Work starts when an image comes near the visible part of the page.
  const nearby = new IntersectionObserver((entries) => {
    for (const { isIntersecting, target } of entries) {
      if (!isIntersecting) continue;
      nearby.unobserve(target);
      const url = uwuUrlOf(target);
      if (url) processImage(target, url);
    }
  }, { rootMargin: '600px' });

  // An image that failed to load may be a .uwu file under another name; its first bytes tell.
  function probe(img) {
    if (img.hasAttribute(STATE)) return;
    const src = img.currentSrc || img.src;
    if (/^https?:/.test(src)) processImage(img, src);
  }

  function consider(img) {
    if (img.hasAttribute(STATE)) return;
    if (img.complete && img.naturalWidth > 0) return; // the page's own picture works
    if (!img.complete && !isUwuUrl(img.currentSrc)) return; // wait: a failure gives an error event
    if (uwuUrlOf(img)) nearby.observe(img);
    else if (img.complete) probe(img);
  }

  function scan(root) {
    if (root.tagName === 'IMG') consider(root);
    for (const img of root.querySelectorAll('img')) consider(img);
  }

  function watchPage() {
    scan(document);
    document.addEventListener('error', (event) => {
      if (event.target instanceof HTMLImageElement) consider(event.target);
    }, true);
    new MutationObserver((mutations) => {
      for (const m of mutations) {
        if (m.type === 'childList') {
          for (const node of m.addedNodes) if (node.nodeType === Node.ELEMENT_NODE) scan(node);
        } else if (m.target.tagName === 'IMG') {
          if (m.target.src === blobUrls.get(m.target)) continue; // our own change
          forget(m.target); // the page gave the image a new address
          consider(m.target);
        }
      }
    }).observe(document.documentElement, {
      childList: true, subtree: true, attributes: true, attributeFilter: ['src', 'srcset'],
    });
    window.addEventListener('pagehide', (event) => {
      if (event.persisted) return; // the page may come back
      for (const url of blobUrls.values()) URL.revokeObjectURL(url);
    });
  }

  watchPage();
})();
