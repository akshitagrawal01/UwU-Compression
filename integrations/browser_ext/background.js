// The toolbar button opens the viewer page for files on this computer.
'use strict';
const api = globalThis.browser ?? globalThis.chrome;
api.action.onClicked.addListener(() => {
  api.tabs.create({ url: api.runtime.getURL('viewer.html') });
});
