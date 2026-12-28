// `tinyjs mcp`: a Model Context Protocol server on stdin and stdout, so a
// coding agent can start the app, see its pages, click, type and take pictures.
// The app side is runtime/testing.js. Speaks the 2026-07-28 protocol, which has
// no handshake, and the older ones that start with `initialize`.
import { connect } from './control-client.js';

const enc = new TextEncoder();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const NEW = ['2026-07-28'];
const OLD = ['2025-11-25', '2025-06-18', '2025-03-26', '2024-11-05'];

const str = (description) => ({ type: 'string', description });
const bool = (description) => ({ type: 'boolean', description });
const num = (description) => ({ type: 'number', description });
const obj = (properties, required = []) => ({ type: 'object', properties, ...(required.length && { required }), additionalProperties: false });
const win = { window: str('Window id. Default: main') };
const wait = { timeout: num('How long to wait for it, in ms. Default: 5000') };
const TARGET = 'What to use: a ref from page_outline ("e12"), "text=Save" or a CSS selector';
const look = { readOnlyHint: true, openWorldHint: false };
const acts = { readOnlyHint: false, openWorldHint: false };

const TOOLS = [
  ['app_start', 'Start this tinyjs app with `tinyjs dev`, or connect to it if it is running already. Edits to the code reload it by themselves. Do this first.',
    obj({ fresh_data: bool('Start it with an empty data folder instead of the developer\'s own data. Ignored if it is already running') }), acts],
  ['app_stop', 'Stop the app, if app_start started it.', obj({}), acts],
  ['app_windows', 'List the open windows: id, title, url, size, visible, focused.', obj({}), look],
  ['app_log', 'What the app\'s backend printed, errors in its pages, and dialogs that opened.', obj({ since: num('Only lines after this number'), lines: num('At most this many. Default: 100') }), look],
  ['page_outline', 'Read a page as text: headings, text, fields and buttons, with a ref for each thing you can use. Much smaller than a picture.', obj({ ...win, selector: str('Only this part of the page') }), look],
  ['page_screenshot', 'A picture of a page, also when its window is hidden or behind others. Without the title bar and menus.', obj({ ...win }), look],
  ['page_click', 'Click something. Waits until it is there, visible and enabled.', obj({ target: str(TARGET), ...win, double: bool('Double-click'), button: { type: 'string', enum: ['left', 'right'] }, ...wait }, ['target']), acts],
  ['page_type', 'Replace the text in a field.', obj({ target: str(TARGET), text: str('The new text'), append: bool('Add to what is there instead'), submit: bool('Press Enter afterwards'), ...win, ...wait }, ['target', 'text']), acts],
  ['page_select', 'Choose an option of a <select>.', obj({ target: str(TARGET), value: str('Its label or value'), ...win, ...wait }, ['target', 'value']), acts],
  ['page_press', 'Press a key in a page, such as "Enter", "Escape", "ArrowDown" or "cmd+k". Not menu shortcuts: use app_event for those.', obj({ key: str('The key'), target: str('Focus this first. ' + TARGET), ...win }, ['key']), acts],
  ['page_wait', 'Wait until a text or element is on the page, or gone.', obj({ text: str('Text to wait for'), selector: str('Or a ref, "text=…" or CSS selector'), gone: bool('Wait until it is gone'), ...win, ...wait }), look],
  ['page_eval', 'Run JavaScript in a page and get the result. An expression, or statements with a return. May use await and `tiny`.', obj({ code: str('The code'), ...win, timeout: num('In ms. Default: 10000') }, ['code']), acts],
  ['backend_call', 'Call a function the backend exports in `api`, as a page would with tiny.api.call.', obj({ method: str('Its name'), params: { type: 'object', description: 'Its parameters', additionalProperties: true } }, ['method']), acts],
  ['app_event', 'Do what happens outside a page: choose a menu or tray item, press a global hotkey, open a link or files with the app, drop files on it.', obj({ kind: { type: 'string', enum: ['menu', 'tray', 'hotkey', 'open-url', 'open-files', 'drop'] }, value: { description: 'The item or hotkey id, the url, or a list of paths. Leave out for a click on the tray icon', anyOf: [{ type: 'string' }, { type: 'array', items: { type: 'string' } }] } }, ['kind']), acts],
  ['app_dialog', 'Say how to answer the next dialog the app opens: a file picker, message box, alert, confirm or prompt. Do it BEFORE the click that opens one. Without it the real dialog opens and the page waits for a person.', obj({ answer: { description: 'true = OK, false = Cancel, or the path, list of paths or text to give', anyOf: [{ type: 'boolean' }, { type: 'string' }, { type: 'array', items: { type: 'string' } }] } }, ['answer']), acts],
].map(([name, description, inputSchema, annotations]) => ({ name, description, inputSchema, annotations }));

const INSTRUCTIONS = `Runs and tests the tinyjs app in this folder. Call app_start, then page_outline to see a page, and act on the refs it gives you. ` +
  `Take a new outline after the page changes. Read app_log when something doesn't work.`;

// start({ freshData }) -> { child, output() }: `tinyjs dev`, from cli.js
export async function serveMcp({ file, version, start }) {
  let app = null;            // the connection
  let mine = null;           // the `tinyjs dev` we started

  async function use() {
    if (app && !app.closed) return app;
    app = null;
    // a backend restart (an edit) drops the connection for a second or two
    for (const end = Date.now() + (mine ? 15000 : 0); ;) {
      try { return app = await connect(file); } catch {}
      if (mine?.exited) throw new Error(`the app stopped:\n${mine.output()}`);
      if (Date.now() >= end) throw new Error(mine ? `the app isn't answering:\n${mine.output()}` : 'the app isn\'t running: call app_start first');
      await sleep(150);
    }
  }
  const windowsText = async () => {
    const list = await (await use()).call('windows');
    return list.length ? list.map((w) => `${w.id}: ${w.title || '(no title)'} ${w.url ?? ''} ${w.width}x${w.height}` +
      (w.minimized ? ' minimized' : w.visible === false ? ' hidden' : '') + (w.focused ? ' focused' : '')).join('\n') : 'No windows are open.';
  };
  const logText = ({ last, lines }) => (lines.map((l) => `${l.n} ${l.level === 'log' ? '' : l.level + ': '}${l.text}`).join('\n') || '(nothing)') + `\n(last line: ${last})`;
  const text = (t) => [{ type: 'text', text: typeof t === 'string' ? t : JSON.stringify(t, null, 2) }];

  const run = {
    async app_start({ fresh_data: freshData }) {
      let already = true;
      try { app = await connect(file); } catch {
        already = false;
        if (mine && !mine.exited) await stop();
        mine = await start({ freshData: !!freshData });
        // the first start may compile things
        for (const end = Date.now() + 120000; ;) {
          try { app = await connect(file); break; } catch {}
          if (mine.exited) throw new Error(`the app didn't start:\n${mine.output()}`);
          if (Date.now() > end) throw new Error(`the app didn't start in 2 minutes:\n${mine.output()}`);
          await sleep(150);
        }
      }
      // a page to look at, if there is going to be one
      for (let i = 0; i < 40 && !(await app.call('windows')).some((w) => w.url && w.url !== 'about:blank'); i++) await sleep(100);
      const info = await app.call('info');
      return text(`${already ? 'It was running already.' + (freshData ? ' It keeps the data it has.' : '') : 'Started.'} Version ${info.version}, data in ${info.data}\n${await windowsText()}`);
    },
    async app_stop() {
      if (!mine || mine.exited) return text(app && !app.closed ? 'I didn\'t start this app, so it is still running.' : 'It isn\'t running.');
      await stop();
      return text('Stopped.');
    },
    app_windows: async () => text(await windowsText()),
    app_log: async ({ since, lines = 100 }) => text(logText(await (await use()).call('log', { since, lines }))),
    page_outline: async (p) => text(await (await use()).call('outline', p)),
    async page_screenshot(p) {
      const s = await (await use()).call('snapshot', { window: p.window });
      const png = await tjs.readFile(s.path);
      await tjs.remove(s.path).catch(() => {});
      return [{ type: 'image', data: base64(png), mimeType: 'image/png' }, { type: 'text', text: `${s.width}x${s.height} pixels` }];
    },
    page_click: async (p) => text('Clicked ' + await (await use()).call('click', p)),
    page_type: async (p) => text('Typed in ' + await (await use()).call('type', p)),
    page_select: async (p) => text('Selected in ' + await (await use()).call('select', p)),
    page_press: async (p) => text(await (await use()).call('press', p)),
    page_wait: async (p) => (await (await use()).call('wait', p), text(p.gone ? 'It is gone.' : 'It is there.')),
    page_eval: async (p) => text(await (await use()).call('eval', p)),
    backend_call: async (p) => text(await (await use()).call('call', p)),
    app_event: async (p) => (await (await use()).call('event', p), text('Done.')),
    app_dialog: async (p) => (await (await use()).call('dialog', p), text('The next dialog gets that answer.')),
  };
  async function stop() {
    const m = mine;
    mine = null;
    if (!m) return;
    // ask first: killing the backend would leave its window to close by itself
    try { await Promise.race([app.call('quit'), sleep(1000)]); await Promise.race([m.done, sleep(3000)]); } catch {}
    app?.close();
    app = null;
    if (!m.exited) { m.kill(); await Promise.race([m.done, sleep(3000)]); }
    await m.cleanup();
  }

  const out = tjs.stdout.getWriter();
  const send = (m) => out.write(enc.encode(JSON.stringify(m) + '\n'));
  const VER = 'io.modelcontextprotocol/protocolVersion';
  async function answer(m) {
    const p = m.params ?? {};
    const asked = p._meta?.[VER];
    const modern = asked !== undefined || m.method === 'server/discover';
    const fail = (code, message, data) => send({ jsonrpc: '2.0', id: m.id, error: { code, message, ...(data && { data }) } });
    const ok = (result) => send({ jsonrpc: '2.0', id: m.id, result: modern ? { resultType: 'complete', ...result } : result });
    if (m.id === undefined || m.id === null) return;          // a notification
    if (asked !== undefined && !NEW.includes(asked)) return fail(-32022, 'Unsupported protocol version', { supported: [...NEW, ...OLD], requested: asked });
    const serverInfo = { name: 'tinyjs', version };
    switch (m.method) {
      case 'server/discover':
        return ok({ supportedVersions: NEW, capabilities: { tools: {} }, instructions: INSTRUCTIONS, ttlMs: 3600000, cacheScope: 'public',
          _meta: { 'io.modelcontextprotocol/serverInfo': serverInfo } });
      case 'initialize':
        return ok({ protocolVersion: OLD.includes(p.protocolVersion) ? p.protocolVersion : OLD[0], capabilities: { tools: {} }, serverInfo, instructions: INSTRUCTIONS });
      case 'ping': return ok({});
      case 'tools/list': return ok({ tools: TOOLS, ...(modern && { ttlMs: 3600000, cacheScope: 'public' }) });
      case 'tools/call': {
        if (!Object.hasOwn(run, String(p.name))) return fail(-32602, 'Unknown tool: ' + p.name);
        const missing = TOOLS.find((t) => t.name === p.name).inputSchema.required?.filter((k) => p.arguments?.[k] === undefined) ?? [];
        try {
          if (missing.length) throw new Error(`${p.name} needs ${missing.join(' and ')}`);
          return ok({ content: await run[p.name](p.arguments ?? {}), isError: false });
        } catch (e) {
          return ok({ content: text(String(e?.message ?? e)), isError: true });
        }
      }
      default: return fail(-32601, 'Method not found: ' + m.method);
    }
  }

  // some clients end a server with a signal rather than by closing stdin
  for (const s of ['SIGTERM', 'SIGINT', 'SIGHUP']) try { tjs.addSignalListener(s, () => stop().finally(() => tjs.exit(0))); } catch {}
  let buf = '';
  const d = new TextDecoder();
  for (const rd = tjs.stdin.getReader(); ;) {
    const { value, done } = await rd.read().catch(() => ({ done: true }));
    if (done) break;
    buf += d.decode(value, { stream: true });
    for (let i; (i = buf.indexOf('\n')) >= 0; buf = buf.slice(i + 1)) {
      const line = buf.slice(0, i).trim();
      if (!line) continue;
      let m;
      try { m = JSON.parse(line); } catch { send({ jsonrpc: '2.0', id: null, error: { code: -32700, message: 'Parse error' } }); continue; }
      if (m && typeof m === 'object' && !Array.isArray(m)) answer(m).catch((e) => console.error(e));
    }
  }
  await stop();      // the client has gone
}

function base64(bytes) {
  let s = '';
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return btoa(s);
}
