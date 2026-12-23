import { test } from 'node:test';
import assert from 'node:assert/strict';

const KEY = 'cokacremote.resume';
const TOKEN = 'ab'.repeat(32);
let seq = 0;

async function page(store) {
  const calls = [];
  globalThis.sessionStorage = {
    getItem: (k) => store.get(k) ?? null,
    setItem: (k, v) => store.set(k, v),
    removeItem: (k) => store.delete(k),
  };
  globalThis.location = { protocol: 'https:', reload() {} };
  globalThis.fetch = async (path, init) => {
    calls.push([path, init?.headers?.['X-CokacRemote-Session']]);
    return { ok: true, status: 200, headers: new Map(), json: async () => ({ session: TOKEN }) };
  };
  const mod = await import(`../web/api.js?case=${++seq}`);
  return { ...mod, calls };
}
const signedIn = (p) => Boolean(p.sessionHeaders()['X-CokacRemote-Session']);

test('a reload keeps the session, and nothing is stored while the page is open', async () => {
  const store = new Map();
  const first = await page(store);
  assert.equal(await first.login('password'), true);
  assert.equal(store.size, 0);
  first.holdSessionForReload();
  assert.equal(signedIn(first), false);

  const second = await page(store);
  assert.equal(second.resumeSession(true), true);
  assert.equal(second.sessionHeaders()['X-CokacRemote-Session'], TOKEN);
  assert.equal(store.size, 0);
  second.logout();
  second.holdSessionForReload();
  assert.equal(store.size, 0);
});

test('opening the page any other way, or too late, signs the session out', async () => {
  for (const [isReload, age] of [[false, 0], [true, 16000], [true, -5000]]) {
    const p = await page(new Map([[KEY, JSON.stringify({ session: TOKEN, at: Date.now() - age })]]));
    assert.equal(p.resumeSession(isReload), false);
    assert.equal(signedIn(p), false);
    assert.deepEqual(p.calls, [['/api/auth/logout', TOKEN]]);
  }
});

test('damaged stored data is ignored', async () => {
  for (const bad of ['{', 'null', '{"session":"x","at":1}']) {
    const p = await page(new Map([[KEY, bad]]));
    assert.equal(p.resumeSession(true), false);
    assert.equal(p.calls.length, 0);
  }
});
