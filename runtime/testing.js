// `tinyjs dev` only: lets `tinyjs mcp` and `tinyjs test` see and use the app
// while it runs. It can read and click every page and call the backend, so a
// built app must not contain it: generateBuild copies this file and passes
// `control` to createApp in dev alone, and test/control/built.js checks that.
//
// It sits on the bridge's own connection to the launcher. attach() reads each
// line from the launcher first and can add lines of its own; sent() sees each
// line on its way out and can answer it instead. The bridge knows nothing else.
//
// Clients connect to a Unix socket in a private folder (a named pipe on
// Windows), never a TCP port, which any web page or program could try. The
// socket's name and a random token are in .build/control.json, readable by this
// user only. First line: the token. Then a JSON line per request,
// { id, op, params }, answered by { id, ok, result | error }.
import { inspect } from 'tjs:utils';

const IS_WIN = tjs.env.OS === 'Windows_NT';
const enc = new TextEncoder();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const hex = (n) => Array.from(crypto.getRandomValues(new Uint8Array(n)), (b) => b.toString(16).padStart(2, '0')).join('');

// ── the log ────────────────────────────────────────────────────────────────
// Imported before the app's own modules, so it has what they print as they load.
const log = [];
let logSeq = 0;
function note(level, text) {
  log.push({ n: ++logSeq, time: Date.now(), level, text });
  if (log.length > 2000) log.shift();
}
for (const level of ['log', 'info', 'warn', 'error', 'debug']) {
  const real = console[level];
  if (typeof real !== 'function') continue;
  console[level] = (...args) => {
    note(level, args.map((a) => (typeof a === 'string' ? a : inspect(a))).join(' '));
    real.apply(console, args);
  };
}

// ── in the page ────────────────────────────────────────────────────────────
// Sent as source, once per document. A thrown { wait } means "not yet": the
// backend asks again until its time is up, so nothing here has to wait, and a
// page that navigates halfway loses nothing.
function pageControl(testing) {
  const C = {};
  const refs = new Map();
  const known = new WeakMap();
  let seq = 0;
  const notYet = (message) => Object.assign(new Error(message), { wait: true });
  const squash = (s) => String(s ?? '').replace(/\s+/g, ' ').trim();
  const short = (s, n = 200) => (s.length > n ? s.slice(0, n - 1) + '…' : s);
  const css = (el) => (el.ownerDocument.defaultView ?? window).getComputedStyle(el);

  const hidden = (el) => {
    const s = css(el);
    return s.display === 'none' || s.visibility === 'hidden' || s.visibility === 'collapse';
  };
  const shown = (el) => {
    if (!el.isConnected) return false;
    if (el.checkVisibility && !el.checkVisibility()) return false;
    const r = el.getBoundingClientRect();
    return css(el).visibility === 'visible' && (r.width > 0 || r.height > 0);
  };
  const ROLES = { BUTTON: 'button', TEXTAREA: 'textbox', NAV: 'navigation', MAIN: 'main', HEADER: 'banner', FOOTER: 'contentinfo',
    ASIDE: 'complementary', FORM: 'form', UL: 'list', OL: 'list', LI: 'listitem', TABLE: 'table', TR: 'row', TD: 'cell', TH: 'columnheader',
    DIALOG: 'dialog', IMG: 'img', SUMMARY: 'button', OPTION: 'option', PROGRESS: 'progressbar', METER: 'meter', FIELDSET: 'group',
    H1: 'heading', H2: 'heading', H3: 'heading', H4: 'heading', H5: 'heading', H6: 'heading', IFRAME: 'iframe', VIDEO: 'video', AUDIO: 'audio', CANVAS: 'canvas' };
  const INPUTS = { button: 'button', submit: 'button', reset: 'button', image: 'button', checkbox: 'checkbox', radio: 'radio',
    range: 'slider', number: 'spinbutton', search: 'searchbox', file: 'file', color: 'color', hidden: '' };
  const role = (el) => {
    const given = el.getAttribute('role');
    if (given) return given.split(' ')[0];
    const tag = el.tagName;
    if (tag === 'A') return el.hasAttribute('href') ? 'link' : '';
    if (tag === 'INPUT') return INPUTS[el.type] ?? 'textbox';
    if (tag === 'SELECT') return el.multiple || el.size > 1 ? 'listbox' : 'combobox';
    if (el.isContentEditable && !el.parentElement?.isContentEditable) return 'textbox';
    return ROLES[tag] ?? '';
  };
  // One line each, with their text as the name
  const LEAF = new Set(['button', 'link', 'heading', 'textbox', 'searchbox', 'checkbox', 'radio', 'switch', 'slider', 'spinbutton',
    'combobox', 'option', 'tab', 'menuitem', 'menuitemcheckbox', 'menuitemradio', 'img', 'file', 'color', 'progressbar', 'meter',
    'video', 'audio', 'canvas', 'iframe']);
  const USABLE = new Set(['button', 'link', 'textbox', 'searchbox', 'checkbox', 'radio', 'switch', 'slider', 'spinbutton', 'combobox',
    'listbox', 'option', 'tab', 'menuitem', 'menuitemcheckbox', 'menuitemradio', 'file', 'color', 'treeitem']);
  const field = (el) => /^(INPUT|TEXTAREA|SELECT)$/.test(el.tagName);
  const name = (el) => {
    const by = el.getAttribute('aria-labelledby');
    const parts = by && by.split(/\s+/).map((i) => el.ownerDocument.getElementById(i)?.textContent).filter(Boolean).join(' ');
    if (squash(parts)) return squash(parts);
    if (squash(el.getAttribute('aria-label'))) return squash(el.getAttribute('aria-label'));
    if (field(el)) {
      const label = [...(el.labels ?? [])].map((l) => l.innerText).join(' ');
      if (squash(label)) return squash(label);
      if (INPUTS[el.type] === 'button' && el.value) return squash(el.value);
      return squash(el.placeholder || el.title || el.name);
    }
    if (el.isContentEditable) return squash(el.getAttribute('placeholder') || el.title);
    return squash(el.innerText || el.getAttribute('alt') || el.title || el.querySelector?.('img[alt]')?.alt);
  };
  // Most frameworks listen at the root, so a div that acts as a button shows
  // it only by its pointer cursor. React also puts an empty onclick on what has
  // a handler, and on the root itself, which says nothing.
  const clickable = (el) => (!!el.onclick && !(el.parentElement === document.body && usableInside(el))) || (el.tabIndex >= 0 && el.hasAttribute('tabindex')) ||
    (css(el).cursor === 'pointer' && !(el.parentElement && css(el.parentElement).cursor === 'pointer') && !el.closest('label'));
  const ref = (el) => {
    let r = known.get(el);
    if (!r) known.set(el, r = 'e' + ++seq);
    refs.set(r, new WeakRef(el));
    return r;
  };
  const kids = (el) => (el.shadowRoot ? el.shadowRoot : el).childNodes;
  const usableInside = (el) => [...el.querySelectorAll('a[href],button,input,select,textarea,[role],[tabindex]')].some((x) => USABLE.has(role(x)) && shown(x));

  C.outline = (selector) => {
    const lines = [];
    let size = 0, cut = false;
    const put = (depth, text) => {
      if (cut) return;
      if ((size += text.length) > 30000) { cut = true; lines.push('… (cut here: ask for part of the page with a selector)'); return; }
      lines.push('  '.repeat(depth) + '- ' + text);
    };
    const describe = (el, r, named) => {
      let s = r;
      if (named) s += ' ' + JSON.stringify(short(named));
      if (/^H[1-6]$/.test(el.tagName)) s += ` [level=${el.tagName[1]}]`;
      if (el.checked || el.getAttribute('aria-checked') === 'true') s += ' [checked]';
      if (el.disabled || el.getAttribute('aria-disabled') === 'true') s += ' [disabled]';
      if (el.getAttribute('aria-selected') === 'true') s += ' [selected]';
      const open = el.getAttribute('aria-expanded');
      if (open) s += open === 'true' ? ' [open]' : ' [closed]';
      if (el === el.ownerDocument.activeElement && el !== document.body) s += ' [focused]';
      if (USABLE.has(r) || r === 'clickable') s += ` [ref=${ref(el)}]`;
      if (el.tagName === 'SELECT') s += `: ${JSON.stringify([...el.selectedOptions].map((o) => squash(o.label)).join(', '))} of ${JSON.stringify([...el.options].slice(0, 30).map((o) => squash(o.label)))}`;
      else if (el.type === 'password') s += el.value ? ': (hidden)' : '';
      else if (field(el) && !['checkbox', 'radio', 'button', 'submit', 'reset', 'image', 'file'].includes(el.type) && el.value) s += ': ' + JSON.stringify(short(el.value));
      else if (el.isContentEditable && r === 'textbox') s += ': ' + JSON.stringify(short(squash(el.innerText)));
      return s;
    };
    const walk = (parent, depth, nodes = kids(parent)) => {
      let text = '';
      let labels = 0;   // a label's words are its field's name already
      const flush = () => { if (squash(text)) put(depth, 'text: ' + short(squash(text), 500)); text = ''; };
      const visit = (nodes) => {
        for (const n of nodes) {
          if (cut) return;
          if (n.nodeType === 3) { if (!labels) text += n.data; continue; }
          if (n.nodeType !== 1 || /^(SCRIPT|STYLE|TEMPLATE|NOSCRIPT|HEAD)$/.test(n.tagName)) continue;
          if (n.tagName === 'SLOT') { visit(n.assignedNodes().length ? n.assignedNodes() : n.childNodes); continue; }
          const s = css(n);
          if (s.display === 'none' || n.getAttribute('aria-hidden') === 'true') continue;
          if (n.tagName === 'BR') { text += ' '; continue; }
          let r = hidden(n) ? '' : role(n);
          if (r === 'presentation' || r === 'none') r = '';
          if (n.tagName === 'INPUT' && !r) continue;
          if (!r && !hidden(n) && n.tagName !== 'BODY' && n.tagName !== 'HTML' && n.tagName !== 'LABEL' && clickable(n)) r = 'clickable';
          if (n.tagName === 'LABEL' && n.control) { labels++; visit(n.childNodes); labels--; continue; }
          if (n.tagName === 'IFRAME') {
            flush();
            let doc = null; try { doc = n.contentDocument; } catch {}
            put(depth, `iframe ${JSON.stringify(short(n.src || n.title))}` + (doc ? '' : ' (another site)'));
            if (doc?.body) walk(doc.body, depth + 1);
            continue;
          }
          if (LEAF.has(r) || r === 'clickable') {
            const inner = !USABLE.has(r) || !field(n) ? usableInside(n) : false;
            flush();
            put(depth, describe(n, r, inner && r === 'clickable' ? '' : name(n)));
            if (inner) walk(n, depth + 1);
            continue;
          }
          if (r) {
            flush();
            const label = squash(n.getAttribute('aria-label'));
            const at = lines.length;
            put(depth, describe(n, r, label));
            const only = !usableInside(n) && !n.querySelector('h1,h2,h3,h4,h5,h6,ul,ol,table,img,iframe') && squash(n.innerText);
            if (only) { if (!cut) lines[at] += ': ' + short(only, 500); } else walk(n, depth + 1);
            continue;
          }
          if (/^(inline|contents)/.test(s.display) && !n.shadowRoot) { visit(n.childNodes); continue; }
          flush();
          walk(n, depth);
        }
      };
      visit(nodes);
      flush();
    };
    if (!document.body) throw notYet('the page has no body yet');
    if (selector) walk(null, 0, [find(selector)]); else walk(document.body, 0);
    return `${squash(document.title) || '(no title)'} (${location.href})\n` + (lines.join('\n') || '(nothing to see)');
  };

  // target: a ref from outline ("e12"), text ("text=Save") or a CSS selector
  const everywhere = (selector, root = document) => {
    const found = [...root.querySelectorAll(selector)];
    for (const el of root.querySelectorAll('*')) if (el.shadowRoot) found.push(...everywhere(selector, el.shadowRoot));
    return found;
  };
  function find(target) {
    target = String(target ?? '');
    if (/^e\d+$/.test(target)) {
      const el = refs.get(target)?.deref();
      if (!el?.isConnected) throw new Error(`${target} isn't on the page any more: take a new outline`);
      return el;
    }
    if (target.startsWith('text=')) {
      const want = squash(target.slice(5)).toLowerCase();
      const all = everywhere('a[href],button,input,select,textarea,summary,[role],[tabindex],label,[contenteditable]').filter(shown);
      const named = all.map((el) => [el, name(el).toLowerCase()]);
      const hit = named.find(([, n]) => n === want) ?? named.find(([, n]) => n.includes(want));
      if (hit) return hit[0];
      // else the smallest thing that says it
      const says = everywhere('body *').filter((el) => shown(el) && squash(el.innerText).toLowerCase().includes(want));
      if (says.length) return says.at(-1);
      throw notYet(`nothing on the page says ${JSON.stringify(target.slice(5))}`);
    }
    let all;
    try { all = everywhere(target); } catch { throw new Error(`${JSON.stringify(target)} isn't a CSS selector, a ref like "e12" or "text=…"`); }
    const el = all.find(shown) ?? all[0];
    if (!el) throw notYet(`nothing matches ${JSON.stringify(target)}`);
    return el;
  }
  const say = (el) => {
    const n = short(name(el), 40);
    return `<${el.tagName.toLowerCase()}${el.id ? '#' + el.id : ''}>` + (n ? ' ' + JSON.stringify(n) : '');
  };
  const ready = (target, covered = false) => {
    let el = find(target);
    if (!shown(el)) throw notYet(`${say(el)} isn't visible`);
    if (el.disabled || el.closest('fieldset:disabled') || el.getAttribute('aria-disabled') === 'true') throw notYet(`${say(el)} is disabled`);
    el.scrollIntoView({ block: 'nearest', inline: 'nearest', behavior: 'instant' });
    if (covered) {
      const r = el.getBoundingClientRect();
      const x = Math.min(Math.max(r.left + r.width / 2, 0), innerWidth - 1), y = Math.min(Math.max(r.top + r.height / 2, 0), innerHeight - 1);
      let top = el.getRootNode().elementFromPoint?.(x, y);
      while (top?.shadowRoot && top !== el && !el.contains(top)) { const in_ = top.shadowRoot.elementFromPoint(x, y); if (!in_ || in_ === top) break; top = in_; }
      if (top && el.ownerDocument === document && top !== el && !el.contains(top) && !top.contains(el) && ![...(el.labels ?? [])].some((l) => l.contains(top)))
        throw notYet(`${say(top)} is in front of ${say(el)}`);
      return [el, { clientX: x, clientY: y }];
    }
    return [el, {}];
  };

  C.click = (target, { double = false, button = 'left' } = {}) => {
    const [el, at] = ready(target, true);
    const right = button === 'right';
    const o = { bubbles: true, cancelable: true, composed: true, view: window, button: right ? 2 : 0, detail: 1, ...at };
    for (const kind of ['mouseover', 'mousemove']) el.dispatchEvent(new MouseEvent(kind, { ...o, detail: 0 }));
    const once = (detail) => {
      el.dispatchEvent(new PointerEvent('pointerdown', { ...o, detail, buttons: right ? 2 : 1, pointerId: 1, isPrimary: true, pointerType: 'mouse' }));
      if (el.dispatchEvent(new MouseEvent('mousedown', { ...o, detail, buttons: right ? 2 : 1 }))) {
        const f = el.closest('a[href],button,input,select,textarea,summary,[tabindex],[contenteditable]');
        if (f) f.focus({ preventScroll: true }); else document.activeElement?.blur?.();
      }
      el.dispatchEvent(new PointerEvent('pointerup', { ...o, detail, pointerId: 1, isPrimary: true, pointerType: 'mouse' }));
      el.dispatchEvent(new MouseEvent('mouseup', { ...o, detail }));
      // follows links, ticks boxes and submits forms, though the page didn't get it from a mouse
      el.dispatchEvent(new MouseEvent(right ? 'contextmenu' : 'click', { ...o, detail }));
    };
    once(1);
    if (double && !right) { once(2); el.dispatchEvent(new MouseEvent('dblclick', { ...o, detail: 2 })); }
    return say(el);
  };

  // React and others watch the element's own value property: set it below them
  const setValue = (el, value) => {
    const proto = el.tagName === 'TEXTAREA' ? HTMLTextAreaElement : el.tagName === 'SELECT' ? HTMLSelectElement : HTMLInputElement;
    Object.getOwnPropertyDescriptor(proto.prototype, 'value').set.call(el, value);
  };
  C.type = (target, text, { append = false, submit = false } = {}) => {
    let [el] = ready(target);
    if (el.tagName === 'LABEL' && el.control) el = el.control;
    text = String(text ?? '');
    el.focus({ preventScroll: true });
    if (field(el) && el.tagName !== 'SELECT' && !['checkbox', 'radio', 'button', 'submit', 'reset', 'image', 'file'].includes(el.type)) {
      if (el.readOnly) throw new Error(`${say(el)} is read-only`);
      const value = append ? el.value + text : text;
      const o = { bubbles: true, cancelable: true, composed: true, data: text, inputType: 'insertText' };
      if (el.dispatchEvent(new InputEvent('beforeinput', o))) {
        setValue(el, value);
        if (el.value !== value && ['number', 'date', 'time', 'color', 'range', 'month', 'week', 'datetime-local'].includes(el.type))
          throw new Error(`${say(el)} doesn't take ${JSON.stringify(value)} (type="${el.type}")`);
        el.dispatchEvent(new InputEvent('input', { ...o, cancelable: false }));
        el.dispatchEvent(new Event('change', { bubbles: true }));
      }
    } else if (el.isContentEditable) {
      const sel = el.ownerDocument.getSelection();
      sel.selectAllChildren(el);
      if (append) sel.collapseToEnd();
      el.ownerDocument.execCommand(text || append ? 'insertText' : 'delete', false, text);
    } else throw new Error(`${say(el)} isn't something to type in`);
    if (submit) C.press('Enter');
    return say(el);
  };

  C.select = (target, value) => {
    const [el] = ready(target);
    if (el.tagName !== 'SELECT') throw new Error(`${say(el)} isn't a <select>: click it and then the choice`);
    const want = (Array.isArray(value) ? value : [value]).map(String);
    const hits = want.map((w) => [...el.options].find((o) => o.value === w || squash(o.label) === squash(w)));
    if (hits.includes(undefined)) throw notYet(`${say(el)} has no option ${JSON.stringify(want[hits.indexOf(undefined)])} (it has ${[...el.options].slice(0, 30).map((o) => JSON.stringify(squash(o.label))).join(', ')})`);
    for (const o of el.options) o.selected = hits.includes(o);
    el.dispatchEvent(new Event('input', { bubbles: true }));
    el.dispatchEvent(new Event('change', { bubbles: true }));
    return say(el);
  };

  // "Enter", "cmd+s", "a". The page's own handlers see the key; what a browser
  // does by itself for a real one is copied for the few that matter.
  const KEYS = { enter: 'Enter', return: 'Enter', esc: 'Escape', escape: 'Escape', tab: 'Tab', space: ' ', backspace: 'Backspace', delete: 'Delete',
    up: 'ArrowUp', down: 'ArrowDown', left: 'ArrowLeft', right: 'ArrowRight', arrowup: 'ArrowUp', arrowdown: 'ArrowDown', arrowleft: 'ArrowLeft',
    arrowright: 'ArrowRight', home: 'Home', end: 'End', pageup: 'PageUp', pagedown: 'PageDown' };
  const CODES = { Enter: 13, Escape: 27, Tab: 9, ' ': 32, Backspace: 8, Delete: 46, ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Home: 36, End: 35, PageUp: 33, PageDown: 34 };
  C.press = (combo, target) => {
    if (target) ready(target)[0].focus({ preventScroll: true });
    const parts = String(combo) === '+' ? ['+'] : String(combo).split('+').map((p) => p.trim() || '+');
    const last = parts.pop();
    const key = KEYS[last.toLowerCase()] ?? (/^f\d{1,2}$/i.test(last) ? last.toUpperCase() : last);
    if ([...key].length > 1 && !CODES[key] && !/^F\d/.test(key)) throw new Error(`no key called ${JSON.stringify(last)}`);
    const mac = /mac/i.test(navigator.platform);
    const mods = { ctrlKey: false, metaKey: false, altKey: false, shiftKey: false };
    for (const p of parts) {
      const m = { cmd: mac ? 'metaKey' : 'ctrlKey', command: mac ? 'metaKey' : 'ctrlKey', meta: 'metaKey', ctrl: 'ctrlKey', control: 'ctrlKey', alt: 'altKey', option: 'altKey', shift: 'shiftKey' }[p.toLowerCase()];
      if (!m) throw new Error(`no modifier called ${JSON.stringify(p)}`);
      mods[m] = true;
    }
    const el = document.activeElement ?? document.body;
    const code = CODES[key] ?? key.toUpperCase().charCodeAt(0);
    const o = { key, code: key.length === 1 && /[a-z]/i.test(key) ? 'Key' + key.toUpperCase() : /^\d$/.test(key) ? 'Digit' + key : key === ' ' ? 'Space' : key,
      keyCode: code, which: code, bubbles: true, cancelable: true, composed: true, ...mods };
    const go = el.dispatchEvent(new KeyboardEvent('keydown', o));
    if (go && !mods.ctrlKey && !mods.metaKey && !mods.altKey) {
      const button = /^(BUTTON|SUMMARY)$/.test(el.tagName) || (el.tagName === 'INPUT' && INPUTS[el.type] === 'button');
      if (key === 'Enter') {
        if (button || (el.tagName === 'A' && el.href)) el.click();
        else if (el.tagName === 'TEXTAREA') C.type(ref(el), '\n', { append: true });
        else if (el.tagName === 'INPUT' && el.form) {
          const by = el.form.querySelector('button:not([type]),button[type=submit],input[type=submit],input[type=image]');
          if (by) by.click(); else el.form.requestSubmit();
        }
      } else if (key === ' ' && (button || ['checkbox', 'radio'].includes(el.type))) el.click();
      else if (key === 'Escape') {
        const d = [...document.querySelectorAll('dialog[open]')].at(-1);
        if (d && d.dispatchEvent(new Event('cancel', { cancelable: true }))) d.close();
      } else if (key === 'Tab') {
        const all = [...document.querySelectorAll('a[href],button,input,select,textarea,summary,[tabindex],[contenteditable]')].filter((x) => x.tabIndex >= 0 && !x.disabled && shown(x));
        if (all.length) all.at((all.indexOf(el) + (mods.shiftKey ? -1 : 1)) % all.length).focus();
      } else if (key === 'Backspace' && field(el) && typeof el.value === 'string') { C.type(ref(el), [...el.value].slice(0, -1).join('')); }
      else if ([...key].length === 1 && (field(el) || el.isContentEditable) && !button && !['checkbox', 'radio'].includes(el.type) && el.tagName !== 'SELECT') C.type(ref(el), key, { append: true });
    }
    el.dispatchEvent(new KeyboardEvent('keyup', o));
    return go ? 'pressed' : 'pressed (the page handled it)';
  };

  C.waitFor = ({ text, selector, gone = false }) => {
    if (document.readyState === 'loading') throw notYet('the page is still loading');
    const what = selector != null ? JSON.stringify(selector) : JSON.stringify(text);
    let there;
    if (selector != null) {
      try { there = shown(find(selector)); } catch (e) { if (!e.wait && !/any more/.test(e.message)) throw e; there = false; }
    } else there = squash(document.body?.innerText).includes(squash(text));   // not what is typed in a field
    if (there === !!gone) throw notYet(gone ? `${what} is still there` : `${what} isn't there`);
    return true;
  };
  C.text = (target) => {
    if (target == null) return document.body?.innerText ?? '';
    const el = find(target);
    return field(el) ? el.value : el.innerText;
  };
  C.count = (selector) => everywhere(selector).filter(shown).length;

  // alert(), confirm() and prompt(). One without an answer opens the real one,
  // which stops the page until somebody clicks it; in a test, it's cancelled.
  let answers = [];
  const tell = (p) => window.__invoke(JSON.stringify({ method: '__control.reply', params: p })).catch(() => {});
  let hooked = false;
  C.answers = (list) => {
    answers = list;
    if (hooked) return;
    hooked = true;
    for (const kind of ['alert', 'confirm', 'prompt']) {
      const real = window[kind];
      window[kind] = (message, preset) => {
        const a = answers.shift();
        tell({ dialog: kind, message: String(message ?? ''), used: a?.id ?? null });
        if (!a && !testing) return real.call(window, message, preset);
        const v = a ? a.value : false;
        if (kind === 'alert') return undefined;
        if (kind === 'confirm') return !!v;
        return v === true ? String(preset ?? '') : v === false || v == null ? null : String(v);
      };
    }
  };
  if (testing) C.answers([]);

  // Whatever eval gives back, as JSON
  C.plain = (v) => {
    if (v === undefined || typeof v === 'function' || typeof v === 'symbol') return v === undefined ? null : String(v);
    if (typeof v === 'bigint') return String(v);
    if (v instanceof Node) return short(v.outerHTML ?? v.textContent ?? String(v), 2000);
    if (v instanceof Error) return String(v);
    if (v instanceof NodeList || v instanceof HTMLCollection) return [...v].map(C.plain);
    if (v instanceof Map || v instanceof Set) return [...v];
    try { return JSON.parse(JSON.stringify(v) ?? 'null'); } catch { return String(v); }
  };
  return C;
}

// ── dialogs ────────────────────────────────────────────────────────────────
const DIALOGS = { open: 'openFile', openmulti: 'openFiles', dir: 'pickFolder', save: 'saveFile', alert: 'alert', confirm: 'confirm', prompt: 'prompt' };
// value: true = OK, false or null = Cancel, else the path(s) or text
function dialogAnswer(op, args, value) {
  const cancel = value === false || value == null;
  if (op === 'alert') return true;
  if (op === 'confirm') return !cancel;
  if (op === 'prompt') return cancel ? null : value === true ? args[1] ?? '' : String(value);
  if (cancel) return null;
  if (op === 'openmulti') return (Array.isArray(value) ? value : [value]).filter((p) => typeof p === 'string');
  const one = Array.isArray(value) ? value[0] : value;
  return typeof one === 'string' ? one : null;
}

const AsyncFunction = (async () => {}).constructor;
// An expression, or statements with a return. A syntax error is found here: in
// the page it would only be silence.
function asBody(code) {
  code = String(code ?? '');
  const expr = `return (${code}\n)`;
  try { new AsyncFunction(expr); return expr; } catch {}
  try { new AsyncFunction(code); return code + '\n'; } catch (e) { throw new Error('syntax error: ' + e.message); }
}

// file: where to say how to connect. dataDir: used instead of the app's own
// data folder. test: a dialog nobody answered is cancelled, not shown.
export function createControl({ file, dataDir = null, test = false }) {
  let app, methods, inject, toLauncher, dir, server;
  const token = hex(32);
  const evals = new Map();   // id -> resolve
  let answers = [];          // [{ id, value }], oldest first
  let answerSeq = 0;
  let lastDialog = 0;

  const windows = async () => (await app.windows()) ?? [];
  // Running code in the app's own pages is what this file is for. The code comes
  // from the developer's test or agent, over a socket only their user can open,
  // and none of it is in a built app (see the top).
  const raw = (win, js) => app.window(win).eval(js);
  const script = (body, id = null) => `(async()=>{const R=(p)=>window.__invoke(JSON.stringify({method:'__control.reply',params:{id:${JSON.stringify(id)},...p}})).catch(()=>{});` +
    `try{const C=window[Symbol.for('tinyjs.control')]??=(${pageControl})(${test});const v=await(async()=>{${body}})();${id ? 'R({ok:true,value:C.plain(v)})' : ''}}` +
    `catch(e){${id ? "R({ok:false,error:e instanceof Error?e.message:String(e),wait:!!(e&&e.wait)})" : ''}}})()`;

  // One question to a page. -> { ok, value | error, wait } or null: no answer
  function ask(win, body, timeout) {
    const id = hex(16);
    return new Promise((resolve) => {
      const t = setTimeout(() => { evals.delete(id); resolve(null); }, timeout);
      evals.set(id, { win, resolve: (r) => { clearTimeout(t); evals.delete(id); resolve(r); } });
      raw(win, script(body, id));
    });
  }
  const silent = (win, ms) => new Error(`the page in window "${win}" didn't answer in ${ms / 1000} s` +
    (Date.now() - lastDialog < 60000 ? `. A dialog may be waiting: ${log.findLast((l) => l.level === 'dialog')?.text}. Say how to answer one before the click that opens it.` : ''));
  async function window_(win) {
    win = String(win ?? 'main');
    const open = await windows();
    if (!open.includes(win)) throw new Error(`there is no window "${win}" (open: ${open.join(', ') || 'none'})`);
    return win;
  }
  // Until the page can answer at all: a script sent while it loads is lost.
  async function awake(win, end) {
    for (;;) {
      const r = await ask(win, `return document.readyState!=='loading'&&!!window.tiny`, 700);
      if (r?.ok && r.value) return;
      if (Date.now() > end) throw silent(win, Date.now() - (end - 5000));
      await sleep(50);
    }
  }
  async function act(p, call) {
    const timeout = p.timeout ?? 5000;
    const end = Date.now() + timeout;
    let win;
    for (;;) {
      try { win = await window_(p.window); break; } catch (e) { if (Date.now() > end) throw e; await sleep(80); }
    }
    for (;;) {
      await awake(win, Math.max(end, Date.now() + 1000));
      const r = await ask(win, 'return ' + call, Math.max(5000, end - Date.now()));
      if (!r) throw silent(win, timeout);
      if (r.ok) return r.value;
      if (!r.wait) throw new Error(r.error);
      if (Date.now() > end) throw new Error(`${r.error} (after ${timeout / 1000} s)`);
      await sleep(80);
    }
  }
  const j = (v) => JSON.stringify(v ?? null);
  const shareAnswers = async () => { for (const w of await windows()) raw(w, script(`C.answers(${j(answers)})`)); };

  const ops = {
    async info() {
      const { version, tinyjs } = await app.info();
      return { version, tinyjs, os: IS_WIN ? 'windows' : /linux/i.test(navigator.platform) ? 'linux' : 'macos', pid: tjs.pid, data: (await app.paths()).data };
    },
    async windows() {
      return Promise.all((await windows()).map(async (id) => {
        const page = await ask(id, 'return {title:document.title,url:location.href}', 1000);
        const st = await app.window(id).getState();
        return { id, ...(page?.value ?? { title: null, url: null }), ...(st && { width: st.width, height: st.height, visible: st.visible, focused: st.focused, minimized: st.minimized }) };
      }));
    },
    outline: (p) => act(p, `C.outline(${j(p.selector)})`),
    click: (p) => act(p, `C.click(${j(p.target)},${j({ double: !!p.double, button: p.button })})`),
    type: (p) => act(p, `C.type(${j(p.target)},${j(p.text)},${j({ append: !!p.append, submit: !!p.submit })})`),
    select: (p) => act(p, `C.select(${j(p.target)},${j(p.value)})`),
    press: (p) => act(p, `C.press(${j(p.key)},${j(p.target)})`),
    wait: (p) => {
      if (p.text == null && p.selector == null) throw new Error('wait for what? give a text or a selector');
      return act(p, `C.waitFor(${JSON.stringify({ text: p.text, selector: p.selector, gone: !!p.gone })})`);
    },
    text: (p) => act(p, `C.text(${j(p.target)})`),
    count: (p) => act(p, `C.count(${j(p.selector)})`),
    // Until the window is open and its page has loaded
    eval_ready: (p) => act({ timeout: 15000, ...p }, `C.count('body')`),
    async eval(p) {
      const body = asBody(p.code);
      const win = await window_(p.window);
      const timeout = p.timeout ?? 10000;
      await awake(win, Date.now() + 5000);
      const r = await ask(win, body, timeout);
      if (!r) throw silent(win, timeout);
      if (!r.ok) throw new Error(r.error);
      return r.value;
    },
    snapshot: async (p) => app.window(await window_(p.window)).snapshot(p.path ?? ''),
    async call(p) {
      if (!Object.hasOwn(methods, String(p.method))) throw new Error(`the backend has no api.${p.method} (it has ${Object.keys(methods).join(', ') || 'none'})`);
      // as JSON both ways, which is what a page would send and get
      const r = await methods[p.method](JSON.parse(j(p.params ?? {})), app, { window: 'main', origin: 'file://' });
      return JSON.parse(j(r));
    },
    // What the user or the system does outside a page
    async event(p) {
      const v = p.value;
      const list = () => { const a = Array.isArray(v) ? v : [v]; if (!a.length || !a.every((x) => typeof x === 'string')) throw new Error(`${p.kind} needs paths`); return JSON.stringify(a); };
      const id = () => { const s = String(v ?? ''); if (!s || /[\r\n]/.test(s)) throw new Error(`${p.kind} needs an id`); return s; };
      if (p.kind === 'menu') {
        if (!(await app.menu.get(id()))?.exists) throw new Error(`the menu has no item with the id "${v}"`);
        inject('MENU ' + id());
      } else if (p.kind === 'tray') inject(v == null ? 'TRAYCLICK' : 'TRAY ' + id());
      else if (p.kind === 'hotkey') { inject('HOTKEY ' + id()); inject('HOTKEYUP ' + id()); }
      else if (p.kind === 'open-url') inject('OPENURL ' + id());
      else if (p.kind === 'open-files') inject('OPENFILES ' + list());
      else if (p.kind === 'drop') inject('DROP ' + list());
      else throw new Error(`unknown kind ${JSON.stringify(p.kind)}: menu, tray, hotkey, open-url, open-files or drop`);
      return true;
    },
    // How to answer the next dialog that opens, native or alert/confirm/prompt
    async dialog(p) {
      answers.push({ id: ++answerSeq, value: p.answer ?? null });
      await shareAnswers();
      await Promise.race([Promise.all((await windows()).map((w) => ask(w, 'return true', 1000))), sleep(1000)]);
      return { waiting: answers.length };
    },
    log: (p) => ({ last: logSeq, lines: log.filter((l) => l.n > (p.since ?? 0)).slice(-(p.lines ?? 200)) }),
    quit: () => { setTimeout(() => app.quit(), 20); return true; },
  };

  async function serve(conn) {
    const { readable, writable } = await conn.opened;
    const w = writable.getWriter();
    const say = (o) => w.write(enc.encode(JSON.stringify(o) + '\n')).catch(() => {});
    const dec = new TextDecoder();
    let buf = '', known = false;
    for (const rd = readable.getReader(); ;) {
      const { value, done } = await rd.read();
      if (done) return;
      buf += dec.decode(value, { stream: true });
      if (!known && buf.length > 200 && !buf.slice(0, 200).includes('\n')) { conn.close(); return; }
      for (let i; (i = buf.indexOf('\n')) >= 0;) {
        const line = buf.slice(0, i);
        buf = buf.slice(i + 1);
        if (!known) {
          if (line !== token) { conn.close(); return; }
          known = true;
          continue;
        }
        let q;
        try { q = JSON.parse(line); } catch { continue; }
        (async () => {
          if (!Object.hasOwn(ops, String(q.op))) throw new Error('unknown op: ' + q.op);
          return ops[q.op](q.params ?? {});
        })().then((result) => say({ id: q.id, ok: true, result: result ?? null }),
                  (e) => say({ id: q.id, ok: false, error: String(e?.message ?? e) }));
      }
    }
  }

  // A page's answer, or word of a dialog it opened. -> true: not for the bridge
  function received(line) {
    if (!line.startsWith('CALL ') || !line.includes('__control.reply')) return false;
    try {
      const sp = line.indexOf(' ', 5);
      const id = line.slice(5, sp);
      const { method, params: p } = JSON.parse(JSON.parse(line.slice(sp + 1))[0]);
      if (method !== '__control.reply') return false;
      toLauncher(`RET ${id} 0 null`);
      if (p.dialog) {
        lastDialog = Date.now();
        note('dialog', `${p.dialog}(${JSON.stringify(p.message)})` + (p.used ? '' : test ? ' had no answer, so it was cancelled' : ''));
        if (p.used) { answers = answers.filter((a) => a.id !== p.used); shareAnswers(); }
        return true;
      }
      const e = evals.get(p.id);
      if (e && id.slice(0, id.lastIndexOf(':')) === e.win) e.resolve(p);
      return true;
    } catch { return false; }
  }

  return {
    dataDir,
    attach(readable, send) {
      toLauncher = send;
      return new ReadableStream({
        start(out) {
          // Never into the middle of a line that is still coming through
          const later = [];
          let passing = false;       // part of a line went on, the rest is to come
          inject = (line) => {
            const bytes = enc.encode(line + '\n');
            if (passing) later.push(bytes); else out.enqueue(bytes);
          };
          (async () => {
            // Bytes go on as they came. Only a line that starts as a page's
            // answer would is held back and read, so big payloads cost nothing.
            const CALL = enc.encode('CALL ');
            const dec = new TextDecoder();
            let held = [], size = 0;   // the line so far, while it may be ours
            const line = (part) => {   // part: up to and with its newline, or a piece
              const ends = part[part.length - 1] === 10;
              if (!passing) {
                held.push(part);
                size += part.length;
                const all = held.length === 1 ? part : held.reduce((to, p) => (to.b.set(p, to.at), to.at += p.length, to), { b: new Uint8Array(size), at: 0 }).b;
                const call = CALL.every((c, i) => i >= all.length || all[i] === c);
                if (call && size < 600 && !ends) { held = [all]; return; }
                if (!call || !dec.decode(all.subarray(0, 600)).includes('__control.reply')) passing = true;
                else if (!ends) { held = [all]; return; }
                else if (received(dec.decode(all.subarray(0, -1)))) { held = []; size = 0; return; }
                out.enqueue(all);
                held = [];
                size = 0;
              } else out.enqueue(part);
              if (ends) { passing = false; for (const b of later.splice(0)) out.enqueue(b); }
            };
            for (const rd = readable.getReader(); ;) {
              const { value, done } = await rd.read();
              if (done) break;
              for (let from = 0; from < value.length;) {
                const i = value.indexOf(10, from);
                const to = i < 0 ? value.length : i + 1;
                line(value.slice(from, to));
                from = to;
              }
            }
            out.close();
          })().catch((e) => out.error(e));
        },
      });
    },
    // -> true: answered here, don't send it
    sent(line) {
      if (!line.startsWith('DLG ')) return false;
      const sp = line.indexOf(' ', 4);
      const id = line.slice(4, sp);
      const [op, ...args] = line.slice(sp + 1).split('\t');
      lastDialog = Date.now();
      const a = answers.shift();
      note('dialog', `${DIALOGS[op] ?? op}(${JSON.stringify(args[0] ?? '')})` + (a ? '' : test ? ' had no answer, so it was cancelled' : ''));
      if (a) shareAnswers();
      if (!a && !test) return false;
      const value = JSON.stringify(dialogAnswer(op, args, a ? a.value : false));
      // q<n>: the backend asked, else a page did
      if (/^q\d+$/.test(id)) inject(`GOT ${id.slice(1)} ${value}`);
      else toLauncher(`RET ${id} 0 ${value}`);
      return true;
    },
    async start(a, api) {
      app = a;
      methods = api ?? {};
      if (!IS_WIN) dir = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-control-XXXXXX');   // 0700
      const socket = IS_WIN ? '\\\\.\\pipe\\tinyjs-control-' + hex(16) : dir + '/s';
      server = await tjs.listen('pipe', socket);
      const { readable } = await server.opened;
      (async () => {
        for (const rd = readable.getReader(); ;) {
          const { value: conn, done } = await rd.read();
          if (done) return;
          serve(conn).catch(() => {});
        }
      })().catch(() => {});
      // Private before the token is in it, whole before anyone finds it
      const tmp = file + '.' + tjs.pid;
      await tjs.writeFile(tmp, new Uint8Array(0));
      if (!IS_WIN) await tjs.chmod(tmp, 0o600);
      await tjs.writeFile(tmp, enc.encode(JSON.stringify({ socket, token, pid: tjs.pid })));
      await tjs.rename(tmp, file);
    },
    async stop() {
      try { if (JSON.parse(new TextDecoder().decode(await tjs.readFile(file))).token === token) await tjs.remove(file); } catch {}
      if (dir) await tjs.remove(dir, { recursive: true }).catch(() => {});
    },
  };
}
