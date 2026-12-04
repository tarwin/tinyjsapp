// SPIKE(file-handles): three ways for a page to read/write a file on disk.
//   rpc  — base64 through tiny.api.call (what exists today)
//   app  — the launcher's app:// handler, /__tiny/spike/f/<name> (native C)
//   loop — this backend's own 127.0.0.1 server (tjs.serve), token-gated
// Prints `file-handles: <KIND> …` lines to the dev console.
const out = (k, m) => console.log(`file-handles: ${k} ${m}`);
const DIR = tjs.env.TINYJS_SPIKE_DIR;
const NAME_OK = /^[A-Za-z0-9_-][A-Za-z0-9._-]*$/;
const fpath = (name) => {
  if (!DIR || !NAME_OK.test(name)) throw new Error('bad name or no TINYJS_SPIKE_DIR');
  return DIR + '/' + name;
};

// base64 without btoa on huge strings (QuickJS has btoa, but chunk it anyway)
const B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
const LUT = new Uint8Array(128); for (let i = 0; i < 64; i++) LUT[B64.charCodeAt(i)] = i;
function toB64(u8) {
  let s = '';
  for (let i = 0; i < u8.length; i += 0xC000) s += btoa(String.fromCharCode.apply(null, u8.subarray(i, i + 0xC000)));
  return s;
}
function fromB64(s) {
  const pad = s.endsWith('==') ? 2 : s.endsWith('=') ? 1 : 0;
  const out = new Uint8Array((s.length / 4) * 3 - pad);
  let o = 0;
  for (let i = 0; i < s.length; i += 4) {
    const n = (LUT[s.charCodeAt(i)] << 18) | (LUT[s.charCodeAt(i + 1)] << 12) |
      (LUT[s.charCodeAt(i + 2)] << 6) | LUT[s.charCodeAt(i + 3)];
    if (o < out.length) out[o++] = n >> 16;
    if (o < out.length) out[o++] = (n >> 8) & 255;
    if (o < out.length) out[o++] = n & 255;
  }
  return out;
}

async function openRW(p) {
  try { return await tjs.open(p, 'r+'); } catch { return await tjs.open(p, 'w+'); }
}
async function readAt(p, at, len) {
  const f = await tjs.open(p, 'r');
  try {
    if (len < 0) len = (await f.stat()).size - at;
    const buf = new Uint8Array(len);
    let got = 0;
    while (got < len) {
      const n = await f.read(buf.subarray(got), at + got);
      if (!n) break;
      got += n;
    }
    return buf.subarray(0, got);
  } finally { await f.close(); }
}
async function writeAt(p, at, bytes) {
  const f = await openRW(p);
  try {
    let done = 0;
    while (done < bytes.length) done += await f.write(bytes.subarray(done), at + done);
    return (await f.stat()).size;
  } finally { await f.close(); }
}
async function op(p, name, n) {
  const f = await openRW(p);
  try {
    if (name === 'truncate') await f.truncate(n);
    if (name === 'fsync') await f.sync();
    return (await f.stat()).size;
  } finally { await f.close(); }
}

// --- loop: token-gated loopback server -----------------------------------
const tok = Array.from(crypto.getRandomValues(new Uint8Array(16)), (b) => b.toString(16).padStart(2, '0')).join('');
let srv = null;
function loopBase() {
  if (srv) return `http://127.0.0.1:${srv.port}`;
  const cors = {
    'access-control-allow-origin': 'app://localhost',
    'access-control-allow-methods': 'GET, PUT, POST',
    'access-control-allow-headers': 'range, content-type',
    'access-control-expose-headers': 'content-range',
    'access-control-max-age': '600',
    'cross-origin-resource-policy': 'cross-origin',
  };
  srv = tjs.serve({
    port: 0, listenIp: '127.0.0.1',
    async fetch(req) {
      if (req.method === 'OPTIONS') return new Response(null, { status: 204, headers: cors });
      const u = new URL(req.url);
      if (u.searchParams.get('t') !== tok || req.headers.get('origin') !== 'app://localhost')
        return new Response('no', { status: 403, headers: cors });
      try {
        const p = fpath(decodeURIComponent(u.pathname.slice(1)));
        if (req.method === 'GET') {
          const m = /^bytes=(\d+)-(\d*)$/.exec(req.headers.get('range') || '');
          const at = m ? +m[1] : 0;
          const len = m && m[2] ? +m[2] - at + 1 : -1;
          const b = await readAt(p, at, len);
          return new Response(b, { status: m ? 206 : 200, headers: { ...cors, 'content-type': 'application/octet-stream' } });
        }
        if (req.method === 'PUT') {
          const b = new Uint8Array(await req.arrayBuffer());
          const size = await writeAt(p, +(u.searchParams.get('at') || 0), b);
          return Response.json({ written: b.length, size }, { headers: cors });
        }
        const size = await op(p, u.searchParams.get('op'), +(u.searchParams.get('n') || 0));
        return Response.json({ size }, { headers: cors });
      } catch (e) {
        return new Response(String(e?.message ?? e), { status: 500, headers: cors });
      }
    },
  });
  return `http://127.0.0.1:${srv.port}`;
}

export const api = {
  setup() {
    return { dir: DIR || null, loop: loopBase(), tok, phase: tjs.env.TINYJS_SPIKE_PHASE || 'bench', durable: tjs.env.TINYJS_SPIKE_DURABLE || 'wal',
      os: tjs.env.OS === 'Windows_NT' ? 'windows' : /linux/i.test(globalThis.navigator?.platform ?? '') ? 'linux' : 'macos', blob: !!tjs.env.TINYJS_SPIKE_BLOB };
  },
  // rpc path
  async rpcWrite({ name, at, b64 }) { return { size: await writeAt(fpath(name), at || 0, fromB64(b64)) }; },
  async rpcRead({ name, at, len }) { return { b64: toB64(await readAt(fpath(name), at || 0, len ?? -1)) }; },
  async rpcOp({ name, op: o, n }) { return { size: await op(fpath(name), o, n) }; },
  // ground truth for checks
  async digest({ name }) {
    const b = await readAt(fpath(name), 0, -1);
    const h = new Uint8Array(await crypto.subtle.digest('SHA-256', b));
    return { size: b.length, sha: Array.from(h.slice(0, 8), (x) => x.toString(16).padStart(2, '0')).join('') };
  },
  line([k, m]) { out(k, m); return true; },
  report() {
    out('INFO', 'done');
    return true;
  },
};
