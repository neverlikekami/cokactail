import test from 'node:test';
import assert from 'node:assert/strict';

const saved = [];
const calls = [];
const uploads = [];
globalThis.window = { addEventListener() {} };
globalThis.document = {
  hidden: false, hasFocus: () => true, addEventListener() {}, getElementById: () => null, body: { append() {} },
  createElement: () => ({ click() { saved.push(this.download); }, remove() {} }),
};
globalThis.localStorage = { getItem: () => null, setItem() {} };
globalThis.sessionStorage = { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.fetch = async (url, init = {}) => {
  calls.push([init.method || 'GET', url, init.body && JSON.parse(init.body)]);
  return { ok: true, status: 200, headers: new Headers({ 'content-type': 'application/json' }), json: async () => ({}), text: async () => '{}' };
};
globalThis.XMLHttpRequest = class {
  headers = {}; upload = {}; status = 200;
  open() {} abort() { this.onabort(); }
  setRequestHeader(k, v) { this.headers[k] = decodeURIComponent(v); }
  send(file) {
    uploads.push([this.headers['X-Relative-Path'] || this.headers['X-Filename'], this.headers['X-Entry-Type'] || 'file']);
    this.id = this.headers['X-Transfer-Id'];
    this.responseText = JSON.stringify({ name: this.headers['X-Filename'], path: `${this.id}/${this.headers['X-Filename']}` });
    setTimeout(() => { this.upload.onprogress({ loaded: file?.size || 0, total: file?.size || 0, lengthComputable: true }); this.onload(); });
  }
};

const { installClipboard } = await import('../web/transfer-clipboard.js');
const { extractClipboardData } = await import('../web/clipboard-data.js');
const wait = (ms = 10) => new Promise((r) => setTimeout(r, ms));
const report = (name, token = 't') => ({ type: 'clipboard-file', files: [{ token, name, size: 3 }] });

function setup() {
  saved.length = calls.length = uploads.length = 0;
  const toasts = [];
  const clip = installClipboard({
    collectItems: async (entries, files) => entries.length
      ? { topLevelNames: [{ name: 'dir', isDir: true }], items: ['dir/a.txt', 'dir/sub/b.txt'].map((relPath) => (
        { relPath, name: relPath.split('/').pop(), file: { name: relPath.split('/').pop(), size: 3 }, size: 3, topLevel: 'dir', isTopDir: true })) }
      : { topLevelNames: files.map((f) => ({ name: f.name })), items: files.map((file) => ({ file, name: file.name, relPath: file.name, topLevel: file.name, isTopDir: false, size: file.size })) },
    getCurrent: () => ({ id: 's1' }), getHostName: () => 'pc',
    showTransferToast: (text, opts) => toasts.push([text, opts]), hideTransferToast() {}, showClipboardSurface() {}, restoreStageFocus() {},
  });
  clip.activeSessionKey();
  return { clip, toasts };
}

test('copying files once only offers them', async () => {
  const { clip, toasts } = setup();
  clip.noteRemoteClipboardAction();
  await clip.handleRemoteMessage(report('a.txt'));
  assert.equal(saved.length, 0);
  assert.equal(toasts.length, 1);
  toasts[0][1].onAction();
  await wait();
  assert.deepEqual(saved, ['a.txt']);
});

test('copying twice saves the files once, whether the host reports before or after the second press', async () => {
  for (const early of [true, false]) {
    const { clip, toasts } = setup();
    clip.noteRemoteClipboardAction();
    if (early) await clip.handleRemoteMessage(report('a.txt', 't1'));
    clip.noteRemoteClipboardAction();
    if (!early) await clip.handleRemoteMessage(report('a.txt', 't1'));
    await wait();
    const before = toasts.length;
    await clip.handleRemoteMessage(report('a.txt', 't2'));
    await wait();
    assert.deepEqual(saved, ['a.txt']);
    assert.equal(toasts.length, before);
  }
});

test('two copies further apart are two separate copies', async () => {
  const { clip } = setup();
  clip.noteRemoteClipboardAction();
  await clip.handleRemoteMessage(report('a.txt'));
  await wait(750);
  clip.noteRemoteClipboardAction();
  await clip.handleRemoteMessage(report('b.txt'));
  await wait();
  assert.deepEqual(saved, []);
});

test('pasting files uploads them, then puts them on the host clipboard', async () => {
  const { clip } = setup();
  const files = [{ name: 'a.txt', size: 3, type: 'text/plain' }, { name: 'b.txt', size: 3, type: 'text/plain' }];
  assert.equal(await clip.syncClipboardBeforePaste({ kind: 'files', files }), true);
  assert.deepEqual(uploads.map(([name]) => name), ['a.txt', 'b.txt']);
  const post = calls.find(([method, url]) => method === 'POST' && url === '/api/clipboard');
  assert.equal(post[2].files.length, 2);
});

test('pasting a folder keeps its structure and puts the folder on the host clipboard', async () => {
  const { clip } = setup();
  const dir = { name: 'dir', isDirectory: true };
  const payload = extractClipboardData({ files: [{ name: 'dir', size: 0 }], items: [{ kind: 'file', webkitGetAsEntry: () => dir }], getData: () => '' });
  assert.deepEqual(payload.entries, [dir]);
  assert.equal(await clip.syncClipboardBeforePaste(payload), true);
  assert.deepEqual(uploads.map(([name]) => name), ['dir/a.txt', 'dir/sub/b.txt']);
  const post = calls.find(([method, url]) => method === 'POST' && url === '/api/clipboard');
  assert.equal(post[2].files.length, 1);
  assert.match(post[2].files[0], /\/dir$/);
});

test('a paste that loses the window still puts the files on the host clipboard, without the keystroke', async () => {
  const { clip, toasts } = setup();
  const ctrl = new AbortController();
  const done = clip.syncClipboardBeforePaste({ kind: 'files', files: [{ name: 'a.txt', size: 3, type: '' }] }, { signal: ctrl.signal });
  await wait(0);
  ctrl.abort('release');
  await done;
  assert.ok(calls.some(([method, url]) => method === 'POST' && url === '/api/clipboard'));
  assert.equal(toasts.length, 1);
});

test('a paste that stalls says so and leaves the host clipboard alone', async () => {
  const { clip, toasts } = setup();
  const ctrl = new AbortController();
  const done = clip.syncClipboardBeforePaste({ kind: 'files', files: [{ name: 'a.txt', size: 3, type: '' }] }, { signal: ctrl.signal });
  await wait(0);
  ctrl.abort('timeout');
  assert.equal(await done, false);
  assert.ok(!calls.some(([method, url]) => method === 'POST' && url === '/api/clipboard'));
  assert.equal(toasts.length, 1);
});

test('listing a large folder counts as progress', async () => {
  const { installClipboard: install } = await import('../web/transfer-clipboard.js');
  setup();
  let alive = 0;
  const clip = install({
    collectItems: async (entries, files, onStep) => { onStep(); onStep(); return { topLevelNames: [], items: [] }; },
    getCurrent: () => ({ id: 's1' }), getHostName: () => 'pc', showTransferToast() {}, hideTransferToast() {},
  });
  clip.activeSessionKey();
  await clip.syncClipboardBeforePaste({ kind: 'files', files: [], entries: [{ isDirectory: true }] }, { keepAlive: () => alive++ });
  assert.equal(alive, 2);
});
