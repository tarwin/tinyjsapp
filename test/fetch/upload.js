// app.upload: what arrives at the server, progress, stopping, and errors.
//   bin/tjs run test/fetch/upload.js
// ci: any
import { uploadFile } from '../../runtime/bridge.js';

const enc = new TextEncoder();
const bytes = (b) => { let s = ''; for (const x of b) s += String.fromCharCode(x); return s; };
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const fails = async (p) => { try { await p; return null; } catch (e) { return e; } };
const until = async (test) => { for (let i = 0; i < 400; i++) { if (test()) return true; await new Promise((r) => setTimeout(r, 10)); } return false; };

// Raw TCP, to see the request exactly as sent. /slow reads 64 KB every 20 ms.
const reqs = [];
const srv = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
(async () => {
  for (const conns = srv.readable.getReader(); ;) {
    const { value: c, done } = await conns.read();
    if (done) return;
    (async () => {
      const { readable, writable } = await c.opened;
      const rd = readable.getReader(), wr = writable.getWriter();
      const r = { head: '', body: 0, keep: [], ended: false }; reqs.push(r);
      let buf = '', need = -1;
      for (;;) {
        const { value, done: d } = await rd.read().catch(() => ({ done: true }));
        if (d) { r.ended = true; return; }
        let part = value;
        if (need < 0) {
          buf += bytes(value);
          const at = buf.indexOf('\r\n\r\n');
          if (at < 0) continue;
          r.head = buf.slice(0, at);
          need = +/content-length: (\d+)/i.exec(r.head)?.[1];
          part = value.subarray(value.length - (buf.length - at - 4));
        }
        r.body += part.length;
        if (r.body < 4000) r.keep.push(...part);
        if (r.head.includes(' /slow ')) await new Promise((x) => setTimeout(x, 20));
        if (r.body >= need) break;
      }
      const [code, extra] = r.head.includes(' /big ') ? ['413 Payload Too Large', ''] : r.head.includes(' /move ') ? ['307 Temporary Redirect', 'Location: /elsewhere\r\n'] : ['201 Created', 'X-Id: 42\r\n'];
      await wr.write(enc.encode(`HTTP/1.1 ${code}\r\nContent-Length: 11\r\n${extra}Connection: close\r\n\r\n{"ok":true}`));
      await wr.close().catch(() => {});
    })();
  }
})();
const base = `http://127.0.0.1:${srv.localPort}`;
const dir = await tjs.makeTempDir(tjs.tmpDir + '/tjs-up-XXXXXX');
const IS_WIN = tjs.env.OS === 'Windows_NT';
const odd = `${dir}/a é日 ,;'${IS_WIN ? '' : '"\\'}.txt`;
await tjs.writeFile(odd, enc.encode('line one\nline two\n'));
const big = dir + '/big.bin';
await tjs.writeFile(big, new Uint8Array(12 * 1024 * 1024));
const text = (r) => new TextDecoder().decode(new Uint8Array(r.keep));

let res = await uploadFile(base + '/raw?a=1', odd, { method: 'put', headers: { 'Content-Type': 'text/plain', Authorization: 'Bearer s"e\\cret' } });
let r = reqs.at(-1);
check('the file is the body', res.status === 201 && text(r) === 'line one\nline two\n', [res.status, text(r)]);
check('  the response is readable', (await res.json()).ok === true && res.headers.get('x-id') === '42');
check('  method, url and headers', r.head.startsWith('PUT /raw?a=1 ') && /content-type: text\/plain/i.test(r.head) && r.head.includes('Bearer s"e\\cret'), r.head);
check('  sent with its length, no waiting', /content-length: 18/i.test(r.head) && !/chunked|expect/i.test(r.head), r.head);

res = await uploadFile(base + '/form', odd, { field: 'file', fields: { title: 'two\nlines "q" @/etc/hosts; type=x', n: 3 }, headers: { 'Content-Type': 'text/plain' } });
r = reqs.at(-1);
check('multipart form', res.ok && /^POST \/form /.test(r.head) && /content-type: multipart\/form-data; boundary=/i.test(r.head) && !/text\/plain/.test(r.head), r.head);
check('  has the file', /name="file"; filename="a é日 ,;'/.test(text(r)) && text(r).includes('line one\nline two\n'), text(r));
check('  has the other fields as given', /name="title"\r\n\r\ntwo\r?\nlines "q" @\/etc\/hosts; type=x\r\n/.test(text(r)) && /name="n"\r\n\r\n3\r\n/.test(text(r)), text(r));

const seen = [];
res = await uploadFile(base + '/slow', big, { onProgress: (p) => seen.push(p) });
check('progress goes 0 → total and never back', res.ok && seen[0].sent === 0 && seen.at(-1).sent === 12582912 && seen.length > 4
  && seen.every((p, i) => p.total === 12582912 && (!i || p.sent > seen[i - 1].sent)), seen);
check('  all of it arrived', reqs.at(-1).body === 12582912, reqs.at(-1).body);

const c = new AbortController();
const t = Date.now();
const p = uploadFile(base + '/slow', big, { signal: c.signal, onProgress: (x) => { if (x.sent > 1e6) c.abort(new Error('stop it')); } });
const e = await fails(p);
check('a signal stops it, with its reason', e?.message === 'stop it' && Date.now() - t < 4000, [String(e), Date.now() - t]);
check('  and the connection closes', await until(() => reqs.at(-1).ended) && reqs.at(-1).body < 12582912, reqs.at(-1).body);
check('a signal already done', (await fails(uploadFile(base, odd, { signal: AbortSignal.abort() })))?.name === 'AbortError');

const small = [];
res = await uploadFile(base + '/big', odd, { onProgress: (x) => small.push(x.sent) });
check('an error status resolves, like fetch', res.status === 413 && !res.ok, res.status);
res = await uploadFile(base + '/move', odd);
check("redirects aren't followed", res.status === 307 && res.headers.get('location') === '/elsewhere', res.status);
const empty = dir + '/empty'; await tjs.writeFile(empty, new Uint8Array(0));
res = await uploadFile(base + '/empty', empty);
check('an empty file', res.ok && reqs.at(-1).body === 0 && /content-length: 0/i.test(reqs.at(-1).head), reqs.at(-1).head);

for (const [what, args, re] of [
  ['a missing file', [base, dir + '/nope'], /can't read/], ['a folder', [base, dir], /not a file/],
  ['a file: url', ['file:///etc/hosts', odd], /only http/], ['no url', [null, odd], /invalid url/],
  ['a bad method', [base, odd, { method: 'A B' }], /invalid method/], ['a bad field name', [base, odd, { field: 'a=b' }], /field name/],
  ['fields without field', [base, odd, { fields: { a: 1 } }], /needs `field`/], ['a header with a line break', [base, odd, { headers: { a: 'b\r\nc: d' } }], /./],
  ['nobody listening', ['http://127.0.0.1:9', odd], /couldn't connect/],
]) { const err = await fails(uploadFile(...args)); check('refuses ' + what, err && re.test(err.message), String(err)); }

await tjs.remove(dir, { recursive: true }).catch(() => {});
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
