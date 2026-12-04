// SPIKE(file-handles) page. See ../../../README.md.
import { getSharedBuffer, SBClient } from './sbclient.js';
const logEl = document.getElementById('log');
const R = [];
const line = (k, m) => { R.push([k, m]); logEl.textContent += k + ' ' + m + '\n'; tiny.api?.call('line', [k, m]).catch(() => {}); };
// Each step is announced first and given a deadline, so a hang names itself.
const step = async (label, fn, sec = 20) => {
  line('STEP', label);
  let to;
  try { await Promise.race([fn(), new Promise((_, rej) => { to = setTimeout(() => rej(new Error('timed out after ' + sec + 's')), sec * 1000); })]); }
  catch (e) { check(false, label + ': ' + (e?.message ?? JSON.stringify(e) ?? String(e))); }
  finally { clearTimeout(to); }
};
const check = (ok, m) => line(ok ? 'PASS' : 'FAIL', m);
const info = (m) => line('INFO', m);
const until = async (f) => { while (!f()) await new Promise((r) => setTimeout(r, 50)); };
const call = (m, p) => tiny.api.call(m, p);
const MB = 1024 * 1024;
const ms = (t0) => Math.round(performance.now() - t0);

function fill(n, seed) {
  const u8 = new Uint8Array(n);
  const u32 = new Uint32Array(u8.buffer, 0, n >> 2);
  let x = seed | 1;
  for (let i = 0; i < u32.length; i++) { x ^= x << 13; x ^= x >>> 17; x ^= x << 5; u32[i] = x; }
  return u8;
}
async function sha(u8) {
  const h = new Uint8Array(await crypto.subtle.digest('SHA-256', u8));
  return Array.from(h.slice(0, 8), (x) => x.toString(16).padStart(2, '0')).join('');
}
function toB64(u8) {
  let s = '';
  for (let i = 0; i < u8.length; i += 0xC000) s += btoa(String.fromCharCode.apply(null, u8.subarray(i, i + 0xC000)));
  return s;
}
function fromB64(s) {
  const bin = atob(s);
  const u8 = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
  return u8;
}

// Windows shared-buffer bench: the page spins synchronously (the UI freezes
// for each op; fine for a measurement), then the buffer moves to a Worker.
async function sbBench() {
  let ab;
  await step('get shared buffer', async () => {
    ab = await getSharedBuffer(64);
    check(ab instanceof ArrayBuffer, `shared buffer arrived: ${ab?.constructor?.name} ${ab?.byteLength} bytes`);
  }, 10);
  if (!ab) return;
  const sb = new SBClient(ab);
  const PAGE = 8192, FILE = 64 * MB, N = 300;
  const offs = Array.from({ length: N }, (_, i) => ((i * 2654435761) % (FILE / PAGE)) * PAGE);
  await step('sb echo', async () => {
    const r = sb.json('POST', 'sb-probe.bin?op=create');
    check(!r.err, 'sb round trip: ' + JSON.stringify(r));
  }, 10);
  // single round trip latency, no disk (stat of the root)
  await step('sb latency', async () => {
    const t0 = performance.now();
    for (let i = 0; i < 2000; i++) sb.json('POST', '?op=stat');
    info(`sb: stat round trip ${((performance.now() - t0) / 2000 * 1000).toFixed(1)} µs`);
  }, 30);
  for (const size of [1, 10, 50]) {
    const name = `sb-bulk-${size}.bin`;
    const data = fill(size * MB, size);
    const want = await sha(data);
    await step(`bulk sb ${size}MB`, async () => {
      sb.json('POST', `${name}?op=truncate&n=0`);
      let t0 = performance.now();
      const r = sb.json('PUT', `${name}?at=0`, data);
      const w = ms(t0);
      if (r.err) throw new Error(r.err);
      const d = await call('digest', { name });
      t0 = performance.now();
      const n = sb.call('GET', `${name}?at=0&len=${data.length}`);
      const back = sb.data(n).slice(); // out of the buffer, as a caller would
      const rd = ms(t0);
      const ok = d.sha === want && (await sha(back)) === want;
      check(ok, `bulk sb ${size}MB: write ${w}ms (${(size / (Math.max(1, w) / 1000)).toFixed(0)} MB/s) read ${rd}ms (${(size / (Math.max(1, rd) / 1000)).toFixed(0)} MB/s)`);
    }, 30);
  }
  await step('pages sb main thread', async () => {
    const name = 'sb-pages.bin';
    sb.json('POST', `${name}?op=create`);
    sb.json('POST', `${name}?op=truncate&n=${FILE}`);
    const pg = fill(PAGE, 7);
    let t0 = performance.now();
    for (const o of offs) sb.call('PUT', `${name}?at=${o}`, pg);
    const w = performance.now() - t0;
    t0 = performance.now();
    let bad = 0;
    for (const o of offs) { const n = sb.call('GET', `${name}?at=${o}&len=${PAGE}`); if (n !== PAGE || sb.data(n)[100] !== pg[100]) bad++; }
    const r = performance.now() - t0;
    check(bad === 0, `pages sb main thread: ${(N / (w / 1000)).toFixed(0)} writes/s, ${(N / (r / 1000)).toFixed(0)} reads/s (8KB, ${bad} bad)`);
  }, 30);
  await step('sb to a Worker', () => new Promise((resolve) => {
    const w = new Worker('/sb-worker.js', { type: 'module' });
    w.onmessage = (e) => { if (e.data.line) line(...e.data.line); if (e.data.end) resolve(); };
    w.onerror = (e) => { line('FAIL', 'sb worker error: ' + (e.message || 'unknown')); resolve(); };
    w.postMessage({ ab, offs, PAGE, FILE }, [ab]);
    info(`after transfer the page's buffer is ${ab.byteLength} bytes (0 = detached)`);
  }), 40);
}

await until(() => window.tiny?.api);
line('STEP', 'page loaded, calling setup');
const S = await call('setup');
if (!S.dir) { line('FAIL', 'TINYJS_SPIKE_DIR is not set'); await call('report', R); throw new Error('no dir'); }
if (S.phase === 'sb') { // Windows: the shared-buffer transport (sbclient.js)
  await sbBench();
  await call('report', R);
  throw new Error('sb phase finished');
}
if (S.phase.startsWith('pg')) {
  // step 3: PGlite on real files (pg-worker.js). pgsb1/pgsb2: the same with
  // TinyFS over the Windows shared buffer instead of sync XHR.
  const viaSB = S.phase.startsWith('pgsb');
  let ab = null;
  if (viaSB) {
    try { ab = await getSharedBuffer(64); } catch (e) { line('FAIL', 'shared buffer: ' + e.message); }
  }
  await new Promise((resolve) => {
    const w = new Worker('/pg-worker.js', { type: 'module' });
    w.onmessage = (e) => { if (e.data.line) line(...e.data.line); if (e.data.end) resolve(); };
    w.onerror = (e) => { line('FAIL', 'pg worker error: ' + (e.message || 'unknown')); resolve(); };
    const phase = viaSB ? 'pg' + S.phase.slice(4) : S.phase;
    w.postMessage({ phase, durable: S.durable, sb: ab }, ab ? [ab] : []);
  });
  await call('report', R);
  throw new Error('pg phase finished'); // stop here; the rest is the bench
}
const APP = '/__tiny/spike/f/';
const LOOP = (name, q = '') => `${S.loop}/${name}?t=${S.tok}${q}`;

// One API, three transports, all async.
const T = {
  rpc: {
    write: (name, at, u8) => call('rpcWrite', { name, at, b64: toB64(u8) }),
    read: async (name, at, len) => fromB64((await call('rpcRead', { name, at, len })).b64),
    op: (name, op, n) => call('rpcOp', { name, op, n }),
  },
  app: {
    write: async (name, at, u8) => (await fetch(APP + name, { method: 'PUT', headers: { 'X-At': String(at) }, body: u8 })).json(),
    read: async (name, at, len) => {
      const h = len < 0 ? {} : { Range: `bytes=${at}-${at + len - 1}` };
      return new Uint8Array(await (await fetch(APP + name, { headers: h })).arrayBuffer());
    },
    op: async (name, op, n) => (await fetch(APP + name + `?op=${op}&n=${n ?? 0}`, { method: 'POST' })).json(),
  },
  loop: {
    write: async (name, at, u8) => (await fetch(LOOP(name, `&at=${at}`), { method: 'PUT', body: u8 })).json(),
    read: async (name, at, len) => {
      const h = len < 0 ? {} : { Range: `bytes=${at}-${at + len - 1}` };
      return new Uint8Array(await (await fetch(LOOP(name), { headers: h })).arrayBuffer());
    },
    op: async (name, op, n) => (await fetch(LOOP(name, `&op=${op}&n=${n ?? 0}`), { method: 'POST' })).json(),
  },
};

// --- probes ---------------------------------------------------------------
{ // did the page's own response carry the COI headers (TINYJS_SPIKE_COI=1)?
  const h = (await fetch(location.href, { cache: 'no-store' })).headers;
  info(`origin ${location.origin} secure ${isSecureContext} crossOriginIsolated ${self.crossOriginIsolated} SAB ${typeof SharedArrayBuffer} (page COOP ${h.get('cross-origin-opener-policy')} COEP ${h.get('cross-origin-embedder-policy')})`);
}
for (const [label, body] of [
  ['ArrayBuffer 1MB', fill(MB, 1).buffer],
  ['Uint8Array 1MB', fill(MB, 2)],
  ['Blob 1MB', new Blob([fill(MB, 3)])],
  ['string 11B', 'hello world'],
]) {
  // WebKitGTK (2.52): webkit_uri_scheme_request_get_http_body() SEGFAULTS the
  // launcher on a Blob body, so the probe is opt-in there (TINYJS_SPIKE_BLOB=1).
  if (label.startsWith('Blob') && S.os === 'linux' && !S.blob) { info('echo Blob skipped on Linux: get_http_body crashes the launcher on a Blob body (TINYJS_SPIKE_BLOB=1 to reproduce)'); continue; }
  await step(`echo ${label}`, async () => {
    const r = await (await fetch('/__tiny/spike/echo', { method: 'PUT', body })).json();
    const want = body.byteLength ?? body.size ?? body.length;
    check(r.len === want, `app:// PUT body ${label}: WebKit gave ${r.how} len ${r.len} (want ${want})`);
  }, 10);
}

// --- bulk: whole-file write + read, verified ------------------------------
for (const size of [1, 10, 50]) {
  const data = fill(size * MB, size);
  const want = await sha(data);
  for (const t of ['rpc', 'app', 'loop']) {
    const name = `bulk-${t}-${size}.bin`;
    if (t === 'rpc' && size > 10) { info('bulk rpc 50MB skipped (base64 through the socket)'); continue; }
    await step(`bulk ${t} ${size}MB`, async () => {
      await T[t].op(name, 'truncate', 0);
      let t0 = performance.now();
      await T[t].write(name, 0, data);
      const w = ms(t0);
      const d = await call('digest', { name });
      t0 = performance.now();
      const back = await T[t].read(name, 0, -1);
      const r = ms(t0);
      const ok = d.sha === want && (await sha(back)) === want;
      check(ok, `bulk ${t} ${size}MB: write ${w}ms (${(size / (w / 1000)).toFixed(0)} MB/s) read ${r}ms (${(size / (r / 1000)).toFixed(0)} MB/s)`);
    }, 30);
  }
}

// --- random 8 KB pages, sequential awaits (what a DB page cache does) -----
const PAGE = 8192, FILE = 64 * MB, N = 300;
const offs = Array.from({ length: N }, (_, i) => ((i * 2654435761) % (FILE / PAGE)) * PAGE);
for (const t of ['rpc', 'app', 'loop']) {
  const name = `pages-${t}.bin`;
  await step(`pages ${t} async`, async () => {
    await T[t].op(name, 'truncate', FILE);
    const pg = fill(PAGE, 7);
    let t0 = performance.now();
    for (const o of offs) await T[t].write(name, o, pg);
    const w = performance.now() - t0;
    t0 = performance.now();
    let bad = 0;
    for (const o of offs) { const b = await T[t].read(name, o, PAGE); if (b.length !== PAGE || b[100] !== pg[100]) bad++; }
    const r = performance.now() - t0;
    check(bad === 0, `pages ${t} async: ${(N / (w / 1000)).toFixed(0)} writes/s, ${(N / (r / 1000)).toFixed(0)} reads/s (8KB, ${bad} bad)`);
  }, 30);
}

// --- the same from a Worker with synchronous XHR (what Emscripten needs) ---
const wres = await new Promise((resolve) => {
  const w = new Worker('/worker.js');
  w.onmessage = (e) => { if (e.data.line) line(...e.data.line); else resolve(e.data); };
  w.onerror = (e) => resolve([['FAIL', 'worker error: ' + (e.message || 'unknown')]]);
  w.postMessage({ loop: S.loop, tok: S.tok, offs, PAGE, FILE });
  setTimeout(() => resolve([['FAIL', 'worker timed out']]), 60000);
});
for (const [k, m] of wres) if (k === 'FAIL' && /worker/.test(m)) line(k, m);

await call('report', R);
