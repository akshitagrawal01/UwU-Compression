// Runs in a hidden frame that belongs to the extension. Web pages may not start an extension's worker, but this
// frame may. The content script talks to it over a MessagePort: { id, buffer } in, { id, blob } or { id, error } out.
// Any page could load this frame too. That is harmless: it only decodes the bytes it is given.
'use strict';

const IDLE_MS = 20000; // stop the worker when unused, which gives its memory back

window.addEventListener('message', (event) => {
  const port = event.ports[0];
  if (!port || event.data !== 'uwu-decoder-port') return;

  let worker = null;
  let idleTimer = 0;
  const waiting = new Set();

  function stopWorker() {
    worker?.terminate();
    worker = null;
  }

  function getWorker() {
    clearTimeout(idleTimer);
    if (worker) return worker;
    worker = new Worker('worker.js', { type: 'module' });
    worker.onmessage = ({ data }) => {
      waiting.delete(data.id);
      port.postMessage(data);
      if (!waiting.size) idleTimer = setTimeout(stopWorker, IDLE_MS);
    };
    worker.onerror = (e) => {
      for (const id of waiting) port.postMessage({ id, error: e.message || 'The decoder stopped' });
      waiting.clear();
      stopWorker();
    };
    return worker;
  }

  port.onmessage = ({ data }) => {
    const { id, buffer } = data || {};
    if (!(buffer instanceof ArrayBuffer)) return;
    waiting.add(id);
    getWorker().postMessage({ id, buffer }, [buffer]);
  };
  port.postMessage({ ready: true });
}, { once: true });
