// Talks to the app `tinyjs dev` is running (runtime/testing.js). Used by
// `tinyjs mcp` and `tinyjs test`.
const enc = new TextEncoder(), dec = new TextDecoder();

// file: the control.json the app wrote. Throws when no app is behind it.
export async function connect(file) {
  let where;
  try { where = JSON.parse(dec.decode(await tjs.readFile(file))); } catch { throw new Error('not running'); }
  let conn, io;
  try {
    conn = await tjs.connect('pipe', where.socket);
    io = await conn.opened;
  } catch { throw new Error('not running'); }   // left by one that was killed
  const w = io.writable.getWriter();
  const waiting = new Map();
  let seq = 0, closed = false;
  let gone;
  const done = new Promise((r) => { gone = r; });
  (async () => {
    const d = new TextDecoder();
    let buf = '';
    for (const rd = io.readable.getReader(); ;) {
      const { value, done: end } = await rd.read();
      if (end) break;
      buf += d.decode(value, { stream: true });
      for (let i; (i = buf.indexOf('\n')) >= 0; buf = buf.slice(i + 1)) {
        const r = JSON.parse(buf.slice(0, i));
        waiting.get(r.id)?.(r);
        waiting.delete(r.id);
      }
    }
  })().catch(() => {}).then(() => {
    closed = true;
    for (const f of waiting.values()) f({ ok: false, error: 'the app closed' });
    waiting.clear();
    gone();
  });
  await w.write(enc.encode(where.token + '\n'));
  return {
    pid: where.pid,
    done,                      // resolves when the app is gone
    get closed() { return closed; },
    async call(op, params = {}) {
      if (closed) throw new Error('the app closed');
      const id = ++seq;
      const r = await new Promise((resolve) => {
        waiting.set(id, resolve);
        w.write(enc.encode(JSON.stringify({ id, op, params }) + '\n')).catch(() => {
          waiting.delete(id);
          resolve({ ok: false, error: 'the app closed' });
        });
      });
      if (!r.ok) throw new Error(r.error);
      return r.result;
    },
    close() { try { conn.close(); } catch {} },
  };
}
