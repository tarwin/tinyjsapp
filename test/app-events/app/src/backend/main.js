// Writes what happens to <temp>/tinyjs-appevents.log, one JSON per line.
// See ../../../README.md.
const LOG = tjs.tmpDir + '/tinyjs-appevents.log';
const lines = [];
const log = (kind, data) => { lines.push(JSON.stringify({ t: Date.now() % 1e7, kind, ...data })); return tjs.writeFile(LOG, new TextEncoder().encode(lines.join('\n') + '\n')); };

// A local server: /slow answers its headers after 10 s, /drip sends for ever.
async function serve(app) {
  const { readable, localPort } = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
  (async () => {
    for (const rd = readable.getReader(); ;) {
      const { value: c, done } = await rd.read();
      if (done) return;
      (async () => {
        const { readable: r, writable: w } = await c.opened;
        const reader = r.getReader(), writer = w.getWriter();
        const path = new TextDecoder().decode((await reader.read()).value).split(' ')[1];
        let gone = false;
        (async () => { try { while (!(await reader.read()).done); } catch {} gone = true; log('server', { path, closed: true }); })();
        const put = (s) => writer.write(new TextEncoder().encode(s));
        if (path === '/drip') {
          await put('HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n');
          while (!gone) { await put('drip\n').catch(() => {}); await new Promise((r) => setTimeout(r, 50)); }
        }
      })().catch(() => {});
    }
  })();
  return localPort;
}

export const api = {
  note: ({ kind, ...data }) => log(kind, data),
  port: async (_p, app) => (globalThis.PORT ??= await serve(app)),
};
export async function init(app) {
  await log('start', { args: tjs.args.slice(1) });
  await log('registered', { ok: await app.hotkey.register('talk', 'ctrl+alt+shift+f9') });
  // a hotkey removed while it's held still reports its release
  setInterval(async () => {
    if (await tjs.stat(LOG + '.unregister').then(() => true, () => false)) {
      await tjs.remove(LOG + '.unregister');
      app.hotkey.unregister('talk');
      await log('unregistered');
    }
    if (await tjs.stat(LOG + '.quit').then(() => true, () => false)) { await tjs.remove(LOG + '.quit'); app.quit(); }
  }, 100);
}
export const onHotkey = (id) => log('down', { id });
export const onHotkeyRelease = (id) => log('up', { id });
export const onSecondLaunch = (info) => { log('second', info); return !info.args.includes('--quiet'); };
export const onWindowState = (s) => log('window', { state: s });
export const onError = (e) => log('error', { ...e, stack: e.stack.length });
