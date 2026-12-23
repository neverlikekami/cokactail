import { formatShortcut, loadShortcuts, sameShortcut, saveShortcut, shortcutFromEvent, SHORTCUT_ACTIONS } from './display-shortcuts.js';
import { t } from './i18n.js';
import { el } from './panel-stream.js';

const LABELS = { next: 'panel.shortcutNext', prev: 'panel.shortcutPrev', number: 'panel.shortcutNumber' };

// One row per action. Click the keys to assign new ones; Escape cancels and Backspace turns it off.
export function displayShortcutFields(parent) {
  const isMac = /Mac|iPhone|iPad/.test(navigator.platform || '');
  const buttons = new Map();
  let recording = null;

  const refresh = () => {
    const shortcuts = loadShortcuts();
    for (const [action, button] of buttons) {
      const active = action === recording;
      button.textContent = active ? t('panel.shortcutPress') : formatShortcut(action, shortcuts[action], isMac) || t('panel.off');
      button.setAttribute('aria-pressed', String(active));
    }
  };
  const stop = () => {
    recording = null;
    refresh();
  };
  const assign = (action, value) => {
    const shortcuts = loadShortcuts();
    if (value && action !== 'number') {
      const other = action === 'next' ? 'prev' : 'next';
      if (sameShortcut(shortcuts[other], value)) saveShortcut(other, null);
    }
    saveShortcut(action, value);
    stop();
  };

  for (const action of SHORTCUT_ACTIONS) {
    const row = el('div', null, 'field');
    const button = el('button', null, 'shortcutKeys');
    button.type = 'button';
    button.setAttribute('aria-label', t(LABELS[action]));
    button.onclick = () => {
      button.focus(); // Safari does not focus a clicked button.
      recording = recording === action ? null : action;
      refresh();
    };
    button.addEventListener('blur', () => { if (recording === action) stop(); });
    button.addEventListener('keydown', (event) => {
      if (recording !== action || event.key === 'Tab') return;
      event.preventDefault();
      event.stopPropagation();
      if (event.repeat) return;
      if (event.key === 'Escape') stop();
      else if (event.key === 'Backspace' && !event.ctrlKey && !event.altKey && !event.metaKey) assign(action, null);
      else {
        const value = shortcutFromEvent(action, event);
        if (value) assign(action, value);
      }
    });
    buttons.set(action, button);
    row.append(el('span', t(LABELS[action])), button);
    parent.append(row);
  }
  parent.append(el('p', t('panel.shortcutHint'), 'sub'));
  refresh();
}
