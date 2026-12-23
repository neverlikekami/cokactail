const STORAGE_KEY = 'cokacremote.displayShortcuts';
const SHIFT = 1, CTRL = 2, ALT = 4, META = 8;

export const SHORTCUT_ACTIONS = ['next', 'prev', 'number'];

// `number` keeps only the modifiers; the digit pressed with them picks the display.
export const DEFAULT_SHORTCUTS = Object.freeze({
  next: Object.freeze({ mods: CTRL | ALT, code: 'ArrowRight' }),
  prev: Object.freeze({ mods: CTRL | ALT, code: 'ArrowLeft' }),
  number: Object.freeze({ mods: CTRL | ALT }),
});

const MODIFIER_CODE = /^(Shift|Control|Alt|Meta|OS)(Left|Right)?$/;
const FUNCTION_KEY = /^F([1-9]|1\d|2[0-4])$/;
const DIGIT = /^(?:Digit|Numpad)([1-9])$/;

// The host sees the modifiers but not the key that completes a shortcut. Alt or Win pressed and
// released alone opens a menu there, so a shortcut needs Ctrl, or is a function key by itself.
function valid(action, value) {
  if (value === null) return true;
  if (!value || !Number.isInteger(value.mods) || value.mods < 0 || value.mods > 15) return false;
  if (action === 'number') return (value.mods & CTRL) !== 0;
  return typeof value.code === 'string' && value.code !== '' && !MODIFIER_CODE.test(value.code) &&
    ((value.mods & CTRL) !== 0 || (value.mods === 0 && FUNCTION_KEY.test(value.code)));
}

function readStored() {
  try {
    const parsed = JSON.parse(localStorage.getItem(STORAGE_KEY) || '{}');
    return parsed && typeof parsed === 'object' ? parsed : {};
  } catch {
    return {};
  }
}

export function loadShortcuts() {
  const stored = readStored();
  return Object.fromEntries(SHORTCUT_ACTIONS.map((action) => [
    action,
    stored[action] !== undefined && valid(action, stored[action]) ? stored[action] : DEFAULT_SHORTCUTS[action],
  ]));
}

export function saveShortcut(action, value) {
  if (!SHORTCUT_ACTIONS.includes(action) || !valid(action, value)) return false;
  try {
    localStorage.setItem(STORAGE_KEY, JSON.stringify({ ...readStored(), [action]: value }));
  } catch {}
  return true;
}

function modsOf(event) {
  return (event.shiftKey ? SHIFT : 0) | (event.ctrlKey ? CTRL : 0) | (event.altKey ? ALT : 0) | (event.metaKey ? META : 0);
}

// AltGr reports Ctrl+Alt on Windows, where it types characters rather than running shortcuts.
const isAltGraph = (event) => Boolean(event.getModifierState?.('AltGraph'));

// What a key press would be stored as while assigning `action`: undefined until the press is
// usable, so the caller keeps waiting while only modifiers are down.
export function shortcutFromEvent(action, event) {
  if (isAltGraph(event) || !event.code || MODIFIER_CODE.test(event.code)) return undefined;
  const mods = modsOf(event);
  if (action === 'number') {
    const value = { mods };
    return DIGIT.test(event.code) && valid(action, value) ? value : undefined;
  }
  // Copy, cut, paste and Ctrl+Alt+Del keep their meaning on the host.
  if ((mods === CTRL || mods === META) && ['KeyC', 'KeyX', 'KeyV'].includes(event.code)) return undefined;
  if ((mods & CTRL) && (mods & ALT) && (event.code === 'Delete' || event.code === 'End')) return undefined;
  const value = { mods, code: event.code };
  return valid(action, value) ? value : undefined;
}

export function sameShortcut(a, b) {
  return Boolean(a && b) && a.mods === b.mods && a.code === b.code;
}

// The display to show for this key press, or null when it is not a display shortcut.
export function displayForShortcut(event, displays, activeId, shortcuts = loadShortcuts()) {
  if (!Array.isArray(displays) || displays.length < 2 || isAltGraph(event)) return null;
  const mods = modsOf(event);
  const index = displays.findIndex((d) => d.id === activeId);
  const step = (delta) => displays[(Math.max(0, index) + delta + displays.length) % displays.length];
  const pressed = { mods, code: event.code };
  if (sameShortcut(shortcuts.next, pressed)) return step(1);
  if (sameShortcut(shortcuts.prev, pressed)) return step(-1);
  const digit = DIGIT.exec(event.code || '');
  if (digit && shortcuts.number && shortcuts.number.mods === mods) return displays[Number(digit[1]) - 1] || null;
  return null;
}

const KEY_NAMES = {
  ArrowRight: '→', ArrowLeft: '←', ArrowUp: '↑', ArrowDown: '↓', Backquote: '`', Minus: '-', Equal: '=',
  BracketLeft: '[', BracketRight: ']', Backslash: '\\', Semicolon: ';', Quote: "'", Comma: ',', Period: '.', Slash: '/',
};

export function formatShortcut(action, value, isMac = false) {
  if (!value) return '';
  const names = isMac
    ? [[CTRL, '⌃'], [ALT, '⌥'], [SHIFT, '⇧'], [META, '⌘']]
    : [[CTRL, 'Ctrl'], [ALT, 'Alt'], [SHIFT, 'Shift'], [META, 'Win']];
  const parts = names.filter(([bit]) => value.mods & bit).map(([, name]) => name);
  parts.push(action === 'number' ? '1–9' : KEY_NAMES[value.code] || value.code.replace(/^(Key|Digit)/, ''));
  return parts.join(isMac ? ' ' : '+');
}
