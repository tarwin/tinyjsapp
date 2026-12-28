// Hotkey releases, uncaught errors reaching onError, and stopping a tiny.fetch.
// The real bridge over its real socket; only the launcher is simulated.
//   bin/tjs run test/app-events/check.js
// ci: any
import { createApp } from '../../runtime/bridge.js';

const enc = new TextEncoder(), dec = new TextDecoder();
const FATAL = tjs.args.find((a) => a.startsWith('--fatal='))?.slice(8);
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const until = async (test, ms = 5000) => { for (const t = Date.now(); Date.now() - t < ms;) { const v = test(); if (v) return v; await new Promise((r) => setTimeout(r, 10)); } return null; };

// the copies below die on purpose, so theirs go inside ours
const base = tjs.env.EV_DIR || tjs.cwd + '/.tmp';
await tjs.makeDir(base, { recursive: true });
const dir = await tjs.makeTempDir(base + '/ev-XXXXXX');
const path = tjs.env.OS === 'Windows_NT' ? '\\\\.\\pipe\\' + dir.split(/[\\/]/).pop() : dir + '/a.sock';
const accept = (await (await tjs.listen('pipe', path)).opened).readable.getReader();
tjs.env.TINYJS_SOCKET = path;

const got = [], errors = [];
let kept = null;
const appPromise = createApp({
  mainWindow: false,
  api: { keep: ({ text }) => { kept = text; } },
  onHotkey: (id) => got.push('down ' + id),
  onHotkeyRelease: (id) => got.push('up ' + id),
  onTray: () => { throw new Error('tray broke'); },
  onError: async (err, app) => {
    errors.push(err);
    if (!FATAL) return;
    // the hook gets time to finish something before the app goes
    await new Promise((r) => setTimeout(r, 200));
    console.log('SAVED ' + JSON.stringify({ message: err.message, source: err.source, fatal: err.fatal, app: typeof app.quit }));
    if (FATAL === 'hang') await new Promise(() => {});
  },
});
const { readable, writable } = await (await accept.read()).value.opened;
const writer = writable.getWriter(), lines = [];
(async () => {
  let buf = '';
  for (const rd = readable.getReader(); ;) {
    const { value, done } = await rd.read();
    if (done) return;
    buf += dec.decode(value, { stream: true });
    for (let i; (i = buf.indexOf('\n')) >= 0; buf = buf.slice(i + 1)) lines.push(buf.slice(0, i));
  }
})();
const send = (line) => writer.write(enc.encode(line + '\n'));
const call = (id, method, params, origin = 'file://') => send(`CALL ${id} ` + JSON.stringify([JSON.stringify({ method, params }), origin]));
const ret = (id) => until(() => lines.find((l) => l.startsWith(`RET ${id} `)));
await appPromise;

if (FATAL) {
  const boom = () => { throw new Error('boom ' + FATAL); };
  if (FATAL === 'rejection') Promise.reject(new Error('boom rejection'));
  else if (FATAL === 'microtask') queueMicrotask(boom);
  else setTimeout(boom, 5);
  await new Promise((r) => setTimeout(r, 8000));
  console.log('STILL ALIVE');
  tjs.exit(0);
}

// A big call, in chunks that split its characters, with a line right behind it
{
  const text = 'é€😀x'.repeat(1000000);      // 10 MB
  const bytes = enc.encode(`CALL main:big ` + JSON.stringify([JSON.stringify({ method: 'keep', params: { text } }), 'file://']) + '\nHOTKEY after\n');
  const from = Date.now();
  for (let i = 0; i < bytes.length; i += 16381) await writer.write(bytes.subarray(i, i + 16381));
  const r = await until(() => lines.find((l) => l.startsWith('RET main:big ')), 30000);
  const ms = Date.now() - from;
  check('a 10 MB call arrives whole', r?.startsWith('RET main:big 0 ') && kept === text, r?.slice(0, 200));
  check('  within 5 s, not a minute', ms < 5000, ms);
  check('  and the line behind it too', await until(() => got.includes('down after')), got);
  got.length = 0;
}

await send('HOTKEY talk'); await send('HOTKEYUP talk');
check('hotkey press and release', await until(() => got.join() === 'down talk,up talk'), got);
check('  the page hears the release', await until(() => lines.some((l) => l.startsWith('EVAL@*') && l.includes('hotkey-release'))), lines);

await call('main:1', 'app.error', { name: 'TypeError', message: 'x is not a function', stack: 'at y', url: 'file:///i.html', line: 3, column: 7 });
await ret('main:1');
const e = errors[0] ?? {};
check('a page error reaches onError', e.source === 'page' && e.window === 'main' && e.name === 'TypeError' && e.message === 'x is not a function'
  && e.line === 3 && e.column === 7 && e.fatal === false && e.time > 0, e);
await call('main:2', 'app.error', { message: 'theirs' }, 'https://site.example');
check("a wrapped site's error doesn't", (await ret('main:2'))?.endsWith(' false') && errors.length === 1, errors);
await call('main:3', 'app.error', { message: 'long', url: 'u'.repeat(99999), line: 'x' });
await ret('main:3');
check('sizes are capped', errors[1]?.url.length === 2000 && errors[1].line === null, errors[1]?.url.length);
await send('NAV ' + JSON.stringify({ window: 'two', kind: 'crash', url: 'file:///i.html' }));
check('a crashed page reaches onError', await until(() => errors[2]?.source === 'crash' && errors[2].window === 'two'), errors[2]);
await send('TRAY x');
check('a hook that throws reaches onError', await until(() => errors[3]?.source === 'backend' && errors[3].message === 'tray broke' && !errors[3].fatal), errors[3]);

// A server that takes the request and never answers.
const srv = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
let open = 0, closed = 0;
(async () => {
  for (const rd = srv.readable.getReader(); ;) {
    const { value: c, done } = await rd.read();
    if (done) return;
    (async () => {
      const r = (await c.opened).readable.getReader();
      open++;
      try { for (;;) if ((await r.read()).done) break; } catch {}
      closed++;
    })();
  }
})();
const url = `http://127.0.0.1:${srv.localPort}/`;
await call('main:4', 'fetch', { url, id: 'f1' });
check('fetch is waiting', await until(() => open === 1), open);
await call('two:1', 'fetch.cancel', { id: 'f1' }); await ret('two:1');
check("another window can't stop it", closed === 0 && !lines.some((l) => l.startsWith('RET main:4')), closed);
await call('main:5', 'fetch.cancel', { id: 'f1' });
check('fetch.cancel ends it', (await ret('main:4'))?.startsWith('RET main:4 1 '), lines.at(-1));
check('  and closes the connection', await until(() => closed === 1), closed);
await call('main:6', 'fetch.cancel', { id: 'f1' });
check('cancelling again is harmless', (await ret('main:6')) === 'RET main:6 0 true', lines.at(-1));

for (const kind of ['timer', 'rejection', 'microtask', 'hang']) {
  const started = Date.now();
  // tjs.exe can't import '../..' from a relative script path
  const self = tjs.env.OS === 'Windows_NT' ? tjs.cwd + '\\test\\app-events\\check.js' : 'test/app-events/check.js';
  const p = tjs.spawn([tjs.exePath, 'run', self, '--fatal=' + kind], { stdout: 'pipe', stderr: 'pipe', env: { ...tjs.env, EV_DIR: dir } });
  const [out, err, st] = await Promise.all([p.stdout.text(), p.stderr.text(), p.wait()]);
  const saved = /SAVED (.*)/.exec(out)?.[1];
  const s = saved ? JSON.parse(saved) : {};
  check(`uncaught ${kind}: onError finishes, then the app ends`, st.exit_status === 1 && s.source === 'backend' && s.fatal === true
    && s.message === 'boom ' + kind && s.app === 'function' && !out.includes('STILL ALIVE') && Date.now() - started < 6000, { st, out, err });
  check('  and it was printed', (out + err).includes('boom ' + kind), { out, err });
}
await tjs.remove(dir, { recursive: true }).catch(() => {});
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
