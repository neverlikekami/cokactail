import test from 'node:test';
import assert from 'node:assert/strict';

const store = new Map();
globalThis.localStorage = { getItem: (k) => store.get(k) ?? null, setItem: (k, v) => store.set(k, String(v)) };
const { DEFAULT_SHORTCUTS, displayForShortcut, formatShortcut, loadShortcuts, saveShortcut, shortcutFromEvent } =
  await import('../web/display-shortcuts.js');

const displays = [{ id: 'a' }, { id: 'b' }, { id: 'c' }];
const press = (code, keys = '', graph = false) => ({
  code, ctrlKey: keys.includes('c'), altKey: keys.includes('a'), shiftKey: keys.includes('s'), metaKey: keys.includes('m'),
  getModifierState: (name) => graph && name === 'AltGraph',
});
const go = (event, active = 'a', list = displays) => displayForShortcut(event, list, active)?.id ?? null;

test('default shortcuts step through the displays, wrap around, and pick by number', () => {
  store.clear();
  assert.equal(go(press('ArrowRight', 'ca')), 'b');
  assert.equal(go(press('ArrowRight', 'ca'), 'c'), 'a');
  assert.equal(go(press('ArrowLeft', 'ca')), 'c');
  assert.equal(go(press('Digit3', 'ca')), 'c');
  assert.equal(go(press('Numpad2', 'ca')), 'b');
  assert.equal(go(press('Digit4', 'ca')), null);
});

test('other keys, extra modifiers, AltGr and a single display are left for the host', () => {
  store.clear();
  assert.equal(go(press('ArrowRight')), null);
  assert.equal(go(press('ArrowRight', 'c')), null);
  assert.equal(go(press('ArrowRight', 'cas')), null);
  assert.equal(go(press('Digit2', 'ca', true)), null);
  assert.equal(go(press('ArrowRight', 'ca'), 'a', [{ id: 'a' }]), null);
});

test('assigned shortcuts replace the defaults and can be turned off', () => {
  store.clear();
  assert.ok(saveShortcut('next', shortcutFromEvent('next', press('F9'))));
  assert.ok(saveShortcut('number', shortcutFromEvent('number', press('Digit1', 'cs'))));
  assert.ok(saveShortcut('prev', null));
  assert.equal(go(press('F9')), 'b');
  assert.equal(go(press('ArrowRight', 'ca')), null);
  assert.equal(go(press('ArrowLeft', 'ca')), null);
  assert.equal(go(press('Digit3', 'cs')), 'c');
});

test('keys that would break typing, the clipboard or Ctrl+Alt+Del cannot be assigned', () => {
  for (const event of [press('KeyA'), press('KeyA', 's'), press('ControlLeft', 'c'), press('KeyC', 'c'), press('KeyV', 'm'),
    press('Delete', 'ca'), press('KeyQ', 'ca', true), press('KeyJ', 'a'), press('KeyJ', 'm'), press('F9', 'a')]) assert.equal(shortcutFromEvent('next', event), undefined);
  assert.equal(shortcutFromEvent('number', press('Digit1')), undefined);
  assert.equal(shortcutFromEvent('number', press('KeyA', 'ca')), undefined);
});

test('damaged settings fall back to the defaults', () => {
  for (const raw of ['not json', '[]', '{"next":{"mods":0,"code":"KeyA"},"prev":5}']) {
    store.set('cokacremote.displayShortcuts', raw);
    assert.deepEqual(loadShortcuts(), { ...DEFAULT_SHORTCUTS });
  }
});

test('shortcuts are shown the way each platform writes them', () => {
  assert.equal(formatShortcut('next', DEFAULT_SHORTCUTS.next), 'Ctrl+Alt+→');
  assert.equal(formatShortcut('number', DEFAULT_SHORTCUTS.number), 'Ctrl+Alt+1–9');
  assert.equal(formatShortcut('next', { mods: 8, code: 'KeyJ' }, true), '⌘ J');
  assert.equal(formatShortcut('prev', null), '');
});
