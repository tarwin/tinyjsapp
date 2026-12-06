// tiny.files: the browser's File System API (WHATWG File System + File
// System Access) on real files, served by the launcher under
// app://localhost/__tiny/files/. One copy of this code runs in the page
// (inside tiny.js: native/gen-client.sh puts it in front) and one in
// Workers (the launcher serves it as the module /__tiny/files.js).
// Spec + reasoning: TODO-file-handles.md.
//
// A handle is { t: grant token, p: path inside the grant ('' = its root),
// name, kind }. Tokens come from the launcher (the app's own folder) or
// the backend (pickers, drops, app.files.grant); the page never names a
// path it wasn't given. Every call is one app:// request carrying the
// token in X-Tiny-Files: fetch() for the async API, synchronous XHR for
// the sync API, which is Worker-only, as in the spec. On Windows a
// Worker's sync calls take a shared buffer instead when forWorker() gave it
// one (chanCall below).
// Must not contain the gen-client raw-string delimiter.
const __tinyFilesMake = (call) => {
  const BASE = '/__tiny/files/';
  const inWorker = typeof WorkerGlobalScope !== 'undefined' && globalThis instanceof WorkerGlobalScope;
  const appPage = () => { try { return location.protocol === 'app:'; } catch { return false; } };
  const unsupported = () => new DOMException(
    'tiny.files needs the page served from app://localhost/ ("pageOrigin": "app" in tinyjs.json)',
    'NotSupportedError');

  // launcher error codes -> the spec's DOMException names (+ .errno)
  const NAMES = {
    ENOENT: 'NotFoundError', ENOTDIR: 'TypeMismatchError', EISDIR: 'TypeMismatchError',
    ENOTEMPTY: 'InvalidModificationError', EEXIST: 'InvalidModificationError',
    ELOCKED: 'NoModificationAllowedError', EACCES: 'NotAllowedError', EROFS: 'NotAllowedError',
    EREVOKED: 'NotAllowedError', ELOOP: 'NotAllowedError', EBADF: 'InvalidStateError',
    ENOSPC: 'QuotaExceededError', EXDEV: 'NotAllowedError', ENOTSUP: 'NotSupportedError',
  };
  const WHY = {
    ENOENT: 'not found', ENOTDIR: 'not a directory', EISDIR: 'is a directory',
    ENOTEMPTY: 'directory not empty', EEXIST: 'already exists',
    ELOCKED: 'locked by another open handle', EACCES: 'not allowed', EROFS: 'read-only access',
    EREVOKED: 'access ended (the page reloaded or navigated, or the window closed)',
    ELOOP: 'symbolic links are not followed', EBADF: 'the handle is closed', ENOSPC: 'disk full',
    EXDEV: 'across volumes', ENOTSUP: 'writes need WebKitGTK 2.40 or newer',
  };
  const fail = (code, what) => {
    const e = code === 'EINVAL'
      ? new TypeError(`${what}: invalid argument`)
      : new DOMException(`${what}: ${WHY[code] || code}`, NAMES[code] || 'UnknownError');
    try { Object.defineProperty(e, 'errno', { value: code }); } catch {}
    return e;
  };

  // why a request failed in transport (not the op): e.cause, for debugging
  const withCause = (e, cause) => { try { Object.defineProperty(e, 'cause', { value: cause }); } catch {} return e; };

  const qstr = (q) => Object.entries(q || {})
    .filter(([, v]) => v !== undefined && v !== null)
    .map(([k, v]) => k + '=' + encodeURIComponent(v)).join('&');
  const url = (op, q) => BASE + op + (q ? '?' + qstr(q) : '');
  const isJson = (ct) => !!ct && ct.startsWith('application/json');

  // async: fetch. Returns parsed JSON, or the Response for a byte read.
  async function areq(t, op, q, body, what, method) {
    if (!appPage()) throw unsupported();
    let r;
    try {
      r = await fetch(url(op, q), {
        method: method || (body ? 'PUT' : 'POST'),
        headers: { 'X-Tiny-Files': t || '-' }, body: body ?? undefined, cache: 'no-store',
      });
    } catch (e) { throw withCause(fail('EACCES', what), e); } // e.g. the page went away mid-request
    if (r.status !== 200) throw withCause(fail('EACCES', what), 'HTTP ' + r.status);
    if (isJson(r.headers.get('content-type'))) {
      const j = await r.json();
      if (j.err) throw fail(j.err, what);
      return j;
    }
    return r;
  }
  // sync: XHR, Workers only. bytes: ask for an ArrayBuffer (a read).
  function xreq(t, op, q, body, what, method, bytes) {
    if (!appPage()) throw unsupported();
    const x = new XMLHttpRequest();
    x.open(method || (body ? 'PUT' : 'POST'), url(op, q), false);
    x.setRequestHeader('X-Tiny-Files', t || '-');
    if (bytes) x.responseType = 'arraybuffer';
    try { x.send(body ?? null); } catch { throw fail('EACCES', what); }
    if (x.status !== 200) throw fail('EACCES', what);
    if (isJson(x.getResponseHeader('content-type'))) {
      const j = JSON.parse(bytes ? new TextDecoder().decode(x.response) : x.responseText);
      if (j.err) throw fail(j.err, what);
      return j;
    }
    return x;
  }

  // Windows: a Worker's sync calls over a WebView2 shared buffer (a
  // "channel") instead of one app:// request each, ~13 µs a call instead
  // of ~1.1 ms. The page keeps one ready and forWorker() hands it over in
  // `transfer`; without one (macOS, Linux, a Worker that got no message, an
  // old WebView2) everything goes over app:// as before. The launcher side,
  // and the protocol, are FilesChan in launcher-win.cc: the offsets below
  // must match its FC_* (Int32 indexes = byte offset / 4).
  const CH = { REQ: 0, RESP: 16, STATE: 32, METHOD: 48, HLEN: 49, BLEN: 50, OUTLEN: 64, OUTKIND: 65,
    SIZE: 33 /* Float64 index */, HDR: 512, HDRMAX: 4096 - 512, DATA: 4096 };
  const enc = new TextEncoder(), dec = new TextDecoder();
  let chan = null; // the Worker's: { id, buf, i32, f64, data, seq, dead }
  // One request; null if the channel can't take it (use app://). The
  // answer is in chan.data until the next call.
  function chanCall(t, op, q, body, method, what, deadline) {
    const c = chan;
    if (!c || c.dead) return null;
    if (c.buf.byteLength === 0 || Atomics.load(c.i32, CH.STATE) === 2) { c.dead = true; return null; }
    const hdr = enc.encode(op + '\n' + (t || '-') + '\n' + qstr(q));
    if (hdr.length > CH.HDRMAX || (body && body.byteLength > c.data.length)) return null;
    new Uint8Array(c.buf, CH.HDR, hdr.length).set(hdr);
    if (body) c.data.set(body);
    c.i32[CH.METHOD] = method === 'GET' ? 0 : method === 'PUT' ? 1 : 2;
    c.i32[CH.HLEN] = hdr.length;
    c.i32[CH.BLEN] = body ? body.byteLength : 0;
    const seq = (c.seq = (c.seq + 1) | 0);
    Atomics.store(c.i32, CH.REQ, seq);
    // parked after a quiet spell: ring (store REQ, then read STATE: see
    // launcher-win.cc for why no wake-up is lost)
    if (Atomics.load(c.i32, CH.STATE) === 1) { try { xreq(t, 'bell', { c: c.id }, null, what); } catch {} }
    // No timeout: an op can rightly take seconds (fsync, a big remove on a
    // share). Belt and braces: still parked 200 ms on, ring again.
    let n = 0, rang = performance.now();
    while (Atomics.load(c.i32, CH.RESP) !== seq) {
      if ((++n & 0x3ff) !== 0) continue;
      const st = c.buf.byteLength === 0 ? 2 : Atomics.load(c.i32, CH.STATE);
      if (st === 2) { c.dead = true; throw fail('EREVOKED', what); }
      const now = performance.now();
      if (deadline && now > deadline) { c.dead = true; return null; }
      if (st === 1 && now - rang > 200) { rang = now; try { xreq(t, 'bell', { c: c.id }, null, what); } catch {} }
    }
    return { kind: c.i32[CH.OUTKIND], n: c.i32[CH.OUTLEN], size: c.f64[CH.SIZE] };
  }
  const chanJson = (r, what) => {
    const j = r.kind === 0 ? JSON.parse(dec.decode(chan.data.subarray(0, r.n))) : { err: 'EINVAL' };
    if (j.err) throw fail(j.err, what);
    return j;
  };
  // fromMessage, in a Worker: take the channel a forWorker() message
  // carries (the first one; later ones stay unused). A channel posted
  // without its transfer list arrives as a copy that nobody answers: a
  // ping with a deadline catches that.
  function useChan(ch) {
    if (chan || !inWorker || !ch || !(ch.buf instanceof ArrayBuffer) || ch.buf.byteLength <= CH.DATA) return;
    chan = {
      id: String(ch.id), buf: ch.buf, i32: new Int32Array(ch.buf, 0, CH.DATA / 4),
      f64: new Float64Array(ch.buf, 0, CH.DATA / 8), data: new Uint8Array(ch.buf, CH.DATA), seq: 0, dead: false,
    };
    chan.seq = Atomics.load(chan.i32, CH.REQ);
    let ok = false;
    try { ok = !!chanCall('-', 'ping', {}, null, 'POST', 'fromMessage', performance.now() + 1000); } catch {}
    if (!ok) chan = null;
  }
  // Code that only uses install() + navigator.storage.getDirectory() in the
  // Worker (SQLite WASM) never calls fromMessage: take a channel from any
  // forWorker() message the Worker receives, at the top of its data or one
  // level down. This module's listener runs before the Worker's own.
  if (inWorker && typeof addEventListener === 'function') {
    const plain = (o) => o && typeof o === 'object' && Object.getPrototypeOf(o) === Object.prototype;
    addEventListener('message', (e) => {
      if (chan || !plain(e.data)) return;
      if (e.data.__tinyFiles === 1) { if (e.data.ch) useChan(e.data.ch); return; }
      for (const k of Object.keys(e.data)) {
        const v = e.data[k];
        if (plain(v) && v.__tinyFiles === 1 && v.ch) { useChan(v.ch); return; }
      }
    });
  }
  // sync calls: the channel, else app://
  function sreq(t, op, q, body, what, method, bytes) {
    if (chan && !chan.dead) {
      const r = chanCall(t, op, q, body, method || (body ? 'PUT' : 'POST'), what);
      if (r && r.kind === 0) return chanJson(r, what);
      if (r && r.kind === 1) { // bytes; past the buffer's size the rest comes in more calls
        const { at = 0, len, ...base } = q;
        const total = Math.max(0, Math.min(len ?? Infinity, r.size - at));
        if (r.n >= total) return { response: chan.data.slice(0, r.n).buffer };
        const out = new Uint8Array(total);
        out.set(chan.data.subarray(0, r.n));
        const got = r.n + sreadInto(t, base, at + r.n, out.subarray(r.n), what);
        return { response: got === total ? out.buffer : out.slice(0, got).buffer };
      }
      // r.kind 2: the answer didn't fit the buffer; null: the request didn't
    }
    return xreq(t, op, q, body, what, method, bytes);
  }
  // a positioned read into v; returns the bytes read (short at EOF)
  function sreadInto(t, q, at, v, what) {
    let off = 0;
    while (off < v.byteLength && chan && !chan.dead) {
      const want = Math.min(v.byteLength - off, chan.data.length);
      const r = chanCall(t, 'read', { ...q, at: at + off, len: want }, null, 'GET', what);
      if (!r) break;
      if (r.kind !== 1) chanJson(r, what);
      v.set(chan.data.subarray(0, r.n), off);
      off += r.n;
      if (r.n < want) return off;
    }
    if (off >= v.byteLength) return off;
    const x = xreq(t, 'read', { ...q, at: at + off, len: v.byteLength - off }, null, what, 'GET', true);
    const got = new Uint8Array(x.response);
    v.set(got, off);
    return off + got.byteLength;
  }
  // a positioned write of v, in buffer-sized pieces
  function swrite(t, q, at, v, what) {
    let off = 0;
    while (off < v.byteLength && chan && !chan.dead) {
      const n = Math.min(v.byteLength - off, chan.data.length);
      const r = chanCall(t, 'write', { ...q, at: at + off }, v.subarray(off, off + n), 'PUT', what);
      if (!r) break;
      chanJson(r, what);
      off += n;
    }
    if (off < v.byteLength) xreq(t, 'write', { ...q, at: at + off }, sendable(v.subarray(off)), what);
  }

  // The page's side: one channel kept ready for the next forWorker().
  const canChan = !inWorker && !!call && typeof window !== 'undefined' && window === window.top
    && typeof globalThis.chrome?.webview?.addEventListener === 'function';
  let chanReady = null, chanWarming = null, chanOff = false;
  const chanArrived = new Map(); // id -> buffer, or id -> resolve while waited for
  if (canChan) {
    globalThis.chrome.webview.addEventListener('sharedbufferreceived', (e) => {
      const id = e.additionalData?.tinyFilesChan;
      if (!id) return;
      const buf = e.getBuffer();
      const w = chanArrived.get(id);
      if (typeof w === 'function') { chanArrived.delete(id); w(buf); } else chanArrived.set(id, buf);
    });
  }
  function warmChan() {
    if (!canChan || chanOff || chanReady || !appPage()) return Promise.resolve();
    return (chanWarming ??= (async () => {
      try {
        const { c } = await areq('-', 'chan', {}, null, 'chan');
        let buf = chanArrived.get(c);
        if (buf) chanArrived.delete(c);
        else {
          buf = await new Promise((res) => {
            chanArrived.set(c, res);
            setTimeout(() => { if (chanArrived.get(c) === res) { chanArrived.delete(c); res(null); } }, 1000);
          });
        }
        if (buf) chanReady = { id: c, buf };
        else chanOff = true;
      } catch { chanOff = true; } // an older WebView2, or the window's limit: app:// it is
      finally { chanWarming = null; }
    })());
  }

  // BufferSource -> Uint8Array view (no copy)
  const u8 = (b, what) => {
    if (b instanceof ArrayBuffer || (typeof SharedArrayBuffer !== 'undefined' && b instanceof SharedArrayBuffer))
      return new Uint8Array(b);
    if (ArrayBuffer.isView(b)) return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
    throw new TypeError(`${what}: expected an ArrayBuffer or a typed array`);
  };
  // What XHR/fetch can send: a copy when the view is part of a bigger
  // buffer (WebKit won't send a view over a WASM heap; a copy of the part
  // is also cheaper than handing over the whole heap) or on shared memory.
  const sendable = (v) => (v.byteOffset !== 0 || v.byteLength !== v.buffer.byteLength
    || (typeof SharedArrayBuffer !== 'undefined' && v.buffer instanceof SharedArrayBuffer) ? v.slice() : v);
  // anything a writable accepts -> bytes. A Blob is ALWAYS read here first:
  // WebKit drops a Blob body on a custom scheme (macOS: arrives empty) or
  // crashes on it (WebKitGTK).
  const toBytes = async (d, what) => {
    if (typeof d === 'string') return new TextEncoder().encode(d);
    if (typeof Blob !== 'undefined' && d instanceof Blob) return new Uint8Array(await d.arrayBuffer());
    if (d && typeof d.arrayBuffer === 'function' && !ArrayBuffer.isView(d)) return new Uint8Array(await d.arrayBuffer());
    return u8(d, what);
  };

  const checkName = (n, what) => {
    n = String(n);
    if (!n || n === '.' || n === '..' || /[/\\\0]/.test(n))
      throw new TypeError(`${what}: ${JSON.stringify(n)} is not a valid name`);
    return n;
  };
  const join = (p, n) => (p && n ? p + '/' + n : p || n);
  // a relative path inside a directory: '/a/b/' and 'a/b' are the same
  const rel = (path, what) => {
    const parts = String(path ?? '').split('/').filter(Boolean);
    parts.forEach((s) => checkName(s, what));
    return parts.join('/');
  };
  const parentOf = (p) => (p.includes('/') ? p.slice(0, p.lastIndexOf('/')) : '');

  const MIME = {
    txt: 'text/plain', md: 'text/markdown', html: 'text/html', htm: 'text/html', css: 'text/css',
    js: 'text/javascript', mjs: 'text/javascript', json: 'application/json', csv: 'text/csv',
    xml: 'application/xml', svg: 'image/svg+xml', png: 'image/png', jpg: 'image/jpeg',
    jpeg: 'image/jpeg', gif: 'image/gif', webp: 'image/webp', avif: 'image/avif', heic: 'image/heic',
    mp3: 'audio/mpeg', m4a: 'audio/mp4', wav: 'audio/wav', flac: 'audio/flac', ogg: 'audio/ogg',
    mp4: 'video/mp4', mov: 'video/quicktime', webm: 'video/webm', pdf: 'application/pdf',
    zip: 'application/zip', wasm: 'application/wasm',
  };
  const mime = (name) => {
    const ext = (/\.([^.]+)$/.exec(name)?.[1] || '').toLowerCase();
    return Object.hasOwn(MIME, ext) ? MIME[ext] : '';
  };

  const H = Symbol('tiny.files.handle');
  const mk = (s) => (s.kind === 'directory' ? new FileSystemDirectoryHandle(s) : new FileSystemFileHandle(s));

  class FileSystemHandle {
    constructor(s) {
      if (!s || typeof s.t !== 'string') throw new TypeError('Illegal constructor');
      Object.defineProperty(this, H, { value: { ...s } });
    }
    get kind() { return this[H].kind; }
    get name() { return this[H].name; }
    async isSameEntry(other) {
      if (!(other instanceof FileSystemHandle) || other.kind !== this.kind) return false;
      const a = this[H], b = other[H];
      if (a.t === b.t && a.p === b.p) return true;
      try {
        const [x, y] = await Promise.all([areq(a.t, 'stat', { p: a.p }, null, 'isSameEntry'),
          areq(b.t, 'stat', { p: b.p }, null, 'isSameEntry')]);
        return x.id === y.id;
      } catch { return false; }
    }
    async queryPermission({ mode = 'read' } = {}) {
      const s = this[H];
      try {
        const i = await areq(s.t, 'info', {}, null, 'queryPermission');
        s.write = i.write;
        return mode === 'readwrite' && !i.write ? 'prompt' : 'granted';
      } catch { return 'denied'; }
    }
    // readwrite on a read grant asks the user (a native confirm, run by the
    // backend). Only the page can ask; a Worker gets 'denied'.
    async requestPermission({ mode = 'read' } = {}) {
      const state = await this.queryPermission({ mode });
      if (state !== 'prompt') return state;
      if (!call) return 'denied';
      const ok = await call('files.upgrade', { t: this[H].t });
      if (ok) this[H].write = true;
      return ok ? 'granted' : 'denied';
    }
    // tinyjs: delete this entry (Chromium has it too)
    async remove({ recursive = false } = {}) {
      const s = this[H];
      await areq(s.t, 'remove', { p: s.p, recursive: recursive ? 1 : 0 }, null, 'remove');
    }
  }

  // write access for a write: on a read grant, ask first (page only)
  const needWrite = async (h, what) => {
    if (h[H].write) return;
    if ((await h.requestPermission({ mode: 'readwrite' })) !== 'granted') throw fail('EROFS', what);
  };

  class FileSystemDirectoryHandle extends FileSystemHandle {
    async getFileHandle(name, { create = false } = {}) { return this.#child(name, 'file', create, 'getFileHandle'); }
    async getDirectoryHandle(name, { create = false } = {}) { return this.#child(name, 'directory', create, 'getDirectoryHandle'); }
    async #child(name, kind, create, what) {
      name = checkName(name, what);
      const s = this[H];
      const p = join(s.p, name);
      try {
        await areq(s.t, 'get', { p, kind, create: create ? 1 : 0 }, null, what);
      } catch (e) {
        if (e.errno !== 'EROFS' || !create) throw e;
        await needWrite(this, what);
        await areq(s.t, 'get', { p, kind, create: 1 }, null, what);
      }
      return mk({ ...s, p, name, kind });
    }
    async removeEntry(name, { recursive = false } = {}) {
      name = checkName(name, 'removeEntry');
      const s = this[H];
      await needWrite(this, 'removeEntry');
      await areq(s.t, 'remove', { p: join(s.p, name), recursive: recursive ? 1 : 0 }, null, 'removeEntry');
    }
    async resolve(h) {
      const a = this[H], b = h instanceof FileSystemHandle ? h[H] : null;
      if (!b || a.t !== b.t) return null;
      if (a.p === b.p) return [];
      if (a.p && !b.p.startsWith(a.p + '/')) return null;
      return (a.p ? b.p.slice(a.p.length + 1) : b.p).split('/');
    }
    async *entries() {
      const s = this[H];
      const { entries } = await areq(s.t, 'list', { p: s.p }, null, 'entries');
      for (const e of entries) yield [e.name, mk({ ...s, p: join(s.p, e.name), name: e.name, kind: e.kind })];
    }
    async *keys() { for await (const [n] of this.entries()) yield n; }
    async *values() { for await (const [, h] of this.entries()) yield h; }
    [Symbol.asyncIterator]() { return this.entries(); }
    // tinyjs: one request for a whole listing, with sizes and times —
    // entries() would cost a request per entry to stat.
    async list({ stat = false, recursive = false } = {}) {
      const s = this[H];
      const { entries } = await areq(s.t, 'list', { p: s.p, stat: stat ? 1 : 0, recursive: recursive ? 1 : 0 }, null, 'list');
      return entries.map((e) => {
        const name = e.name.slice(e.name.lastIndexOf('/') + 1);
        const out = { path: e.name, name, kind: e.kind };
        if (stat) { out.size = e.size; out.lastModified = e.mtime; }
        Object.defineProperty(out, 'handle', {
          get: () => mk({ ...s, p: join(s.p, e.name), name, kind: e.kind }), enumerable: false,
        });
        return out;
      });
    }
  }

  class FileSystemFileHandle extends FileSystemHandle {
    // { lazy: true } (tinyjs): a File-shaped object that reads only the
    // ranges asked for; not a real Blob (see LazyFile).
    async getFile({ lazy = false } = {}) {
      const s = this[H];
      if (lazy) {
        const st = await areq(s.t, 'stat', { p: s.p }, null, 'getFile');
        return new LazyFile(s, 0, st.size, s.name, mime(s.name), st.mtime);
      }
      const r = await areq(s.t, 'read', { p: s.p }, null, 'getFile', 'GET');
      const buf = await r.arrayBuffer();
      return new File([buf], s.name, { type: mime(s.name), lastModified: Number(r.headers.get('X-Mtime')) || Date.now() });
    }
    async createWritable({ keepExistingData = false, mode = 'siloed' } = {}) {
      const s = this[H];
      await needWrite(this, 'createWritable');
      const o = await areq(s.t, 'open', {
        p: s.p, mode: mode === 'exclusive' ? 'writable-x' : 'writable', keep: keepExistingData ? 1 : 0,
      }, null, 'createWritable');
      return makeWritable(s.t, o.f);
    }
    async createSyncAccessHandle({ mode = 'readwrite' } = {}) {
      if (!inWorker) throw new DOMException('createSyncAccessHandle: only in a dedicated Worker', 'InvalidStateError');
      if (!['readwrite', 'read-only', 'readwrite-unsafe'].includes(mode)) throw new TypeError(`createSyncAccessHandle: bad mode ${mode}`);
      const s = this[H];
      const o = await areq(s.t, 'open', { p: s.p, mode }, null, 'createSyncAccessHandle');
      return new FileSystemSyncAccessHandle(s.t, o.f, mode === 'read-only');
    }
    // move(name) | move(dir) | move(dir, name)
    async move(a, b) {
      const s = this[H];
      let dir = null, name = s.name;
      if (typeof a === 'string') name = a;
      else { dir = a; if (b != null) name = b; }
      name = checkName(name, 'move');
      if (dir && !(dir instanceof FileSystemDirectoryHandle)) throw new TypeError('move: not a directory handle');
      if (dir && dir[H].t !== s.t) throw new DOMException('move: between different grants is not supported', 'NotAllowedError');
      await needWrite(this, 'move');
      const fileGrant = s.p === '';
      const to = fileGrant ? name : join(dir ? dir[H].p : parentOf(s.p), name);
      if (fileGrant && dir) throw new DOMException('move: a file granted on its own can only be renamed', 'NotAllowedError');
      await areq(s.t, 'move', { p: s.p, to }, null, 'move');
      if (!fileGrant) s.p = to;
      s.name = name;
    }
    // tinyjs: an app:// URL for this file (read-only, Range-capable, valid
    // while the grant lives) for <video>/<audio>/<img> and range readers.
    async url() {
      const s = this[H];
      const { url: u } = await areq(s.t, 'url', { p: s.p }, null, 'url');
      return new URL(u, location.href).href;
    }
  }

  // A File-shaped view of [start, end) of a file on disk, read on demand.
  // JS can't make a real lazy Blob, so `instanceof Blob` is false: use
  // .blob() (or .slice(a, b).blob()) where a real one is needed.
  class LazyFile {
    #s; #start; #end;
    constructor(s, start, end, name, type, lastModified) {
      this.#s = s; this.#start = start; this.#end = end;
      this.name = name; this.type = type; this.lastModified = lastModified;
      this.webkitRelativePath = '';
    }
    get size() { return this.#end - this.#start; }
    slice(a = 0, b = this.size, type = '') {
      const n = this.size;
      const cl = (x) => (x < 0 ? Math.max(n + x, 0) : Math.min(x, n));
      const s0 = cl(a), e0 = Math.max(cl(b), s0);
      return new LazyFile(this.#s, this.#start + s0, this.#start + e0, this.name, type, this.lastModified);
    }
    async #read(at, len) {
      if (len <= 0) return new ArrayBuffer(0);
      const r = await areq(this.#s.t, 'read', { p: this.#s.p, at, len }, null, 'read', 'GET');
      return r.arrayBuffer();
    }
    arrayBuffer() { return this.#read(this.#start, this.size); }
    async bytes() { return new Uint8Array(await this.arrayBuffer()); }
    async text() { return new TextDecoder().decode(await this.arrayBuffer()); }
    async blob() { return new Blob([await this.arrayBuffer()], { type: this.type }); }
    stream() {
      let at = this.#start;
      const end = this.#end;
      return new ReadableStream({
        pull: async (c) => {
          if (at >= end) { c.close(); return; }
          const n = Math.min(4 << 20, end - at);
          const b = await this.#read(at, n);
          at += n;
          c.enqueue(new Uint8Array(b));
        },
      });
    }
  }

  const CHUNK = 16 << 20; // one write request at most
  class FileSystemWritableFileStream extends WritableStream {
    async write(data) {
      const w = this.getWriter();
      try { await w.write(data); } finally { w.releaseLock(); }
    }
    async seek(position) { return this.write({ type: 'seek', position }); }
    async truncate(size) { return this.write({ type: 'truncate', size }); }
  }
  // The writable writes into a swap file beside the target; close()
  // renames it over the target (atomic), abort() deletes it. As the spec.
  function makeWritable(t, f) {
    let pos = 0;
    const num = (v, what) => {
      if (typeof v !== 'number' || !(v >= 0) || !Number.isSafeInteger(v)) throw new TypeError(`${what}: bad position`);
      return v;
    };
    return new FileSystemWritableFileStream({
      async write(chunk) {
        let data = chunk, at = pos;
        const params = chunk && typeof chunk === 'object' && !ArrayBuffer.isView(chunk)
          && !(chunk instanceof ArrayBuffer) && !(typeof Blob !== 'undefined' && chunk instanceof Blob)
          && 'type' in chunk;
        if (params) {
          if (chunk.type === 'seek') { pos = num(chunk.position, 'seek'); return; }
          if (chunk.type === 'truncate') {
            const n = num(chunk.size, 'truncate');
            await areq(t, 'ftruncate', { f, n }, null, 'truncate');
            if (pos > n) pos = n;
            return;
          }
          if (chunk.type !== 'write') throw new TypeError(`write: unknown type ${chunk.type}`);
          if (chunk.data === undefined) throw new TypeError('write: no data');
          data = chunk.data;
          if (chunk.position != null) at = num(chunk.position, 'write');
        }
        const b = await toBytes(data, 'write');
        for (let o = 0; o < b.length; o += CHUNK)
          await areq(t, 'write', { f, at: at + o }, sendable(b.subarray(o, Math.min(b.length, o + CHUNK))), 'write');
        pos = at + b.length;
      },
      async close() { await areq(t, 'close', { f, commit: 1 }, null, 'close'); },
      async abort() { await areq(t, 'close', { f, commit: 0 }, null, 'abort').catch(() => {}); },
    });
  }

  // The spec's sync access handle (Worker only): blocking calls, a file
  // cursor that read/write without `at` advance.
  class FileSystemSyncAccessHandle {
    #t; #f; #ro; #pos = 0; #closed = false;
    constructor(t, f, ro) { this.#t = t; this.#f = f; this.#ro = ro; }
    #live() { if (this.#closed) throw new DOMException('the access handle is closed', 'InvalidStateError'); }
    read(buffer, { at } = {}) {
      this.#live();
      const v = u8(buffer, 'read');
      const p = at ?? this.#pos;
      if (!v.byteLength) return 0;
      const n = sreadInto(this.#t, { f: this.#f }, p, v, 'read');
      this.#pos = p + n;
      return n;
    }
    write(buffer, { at } = {}) {
      this.#live();
      if (this.#ro) throw new DOMException('write: the handle is read-only', 'NoModificationAllowedError');
      const v = u8(buffer, 'write');
      const p = at ?? this.#pos;
      if (v.byteLength) swrite(this.#t, { f: this.#f }, p, v, 'write');
      this.#pos = p + v.byteLength;
      return v.byteLength;
    }
    truncate(n) {
      this.#live();
      if (this.#ro) throw new DOMException('truncate: the handle is read-only', 'NoModificationAllowedError');
      sreq(this.#t, 'ftruncate', { f: this.#f, n }, null, 'truncate');
      if (this.#pos > n) this.#pos = n;
    }
    getSize() { this.#live(); return sreq(this.#t, 'fsize', { f: this.#f }, null, 'getSize').size; }
    flush() { this.#live(); if (!this.#ro) sreq(this.#t, 'flush', { f: this.#f }, null, 'flush'); }
    close() {
      if (this.#closed) return;
      this.#closed = true;
      try { sreq(this.#t, 'close', { f: this.#f }, null, 'close'); } catch {}
    }
  }

  // tinyjs extension: blocking directory ops by path, in a Worker. The
  // standard has none, and Emscripten filesystems (PGlite) need them.
  function syncDirectory(dir) {
    if (!inWorker) throw new DOMException('syncDirectory: only in a dedicated Worker', 'InvalidStateError');
    if (!(dir instanceof FileSystemDirectoryHandle)) throw new TypeError('syncDirectory: not a directory handle');
    const s = dir[H];
    const P = (path, what) => join(s.p, rel(path, what));
    return {
      stat(path) {
        const r = sreq(s.t, 'stat', { p: P(path, 'stat') }, null, 'stat');
        return { kind: r.kind, size: r.size, lastModified: r.mtime, mode: r.mode };
      },
      readdir(path = '') { return sreq(s.t, 'list', { p: P(path, 'readdir') }, null, 'readdir').entries.map((e) => e.name); },
      list(path = '', { stat = false, recursive = false } = {}) {
        return sreq(s.t, 'list', { p: P(path, 'list'), stat: stat ? 1 : 0, recursive: recursive ? 1 : 0 }, null, 'list').entries
          .map((e) => (stat ? { path: e.name, kind: e.kind, size: e.size, lastModified: e.mtime } : { path: e.name, kind: e.kind }));
      },
      mkdir(path, { recursive = false } = {}) { sreq(s.t, 'mkdir', { p: P(path, 'mkdir'), recursive: recursive ? 1 : 0 }, null, 'mkdir'); },
      rmdir(path) { sreq(s.t, 'rmdir', { p: P(path, 'rmdir') }, null, 'rmdir'); },
      unlink(path) { sreq(s.t, 'unlink', { p: P(path, 'unlink') }, null, 'unlink'); },
      remove(path, { recursive = false } = {}) { sreq(s.t, 'remove', { p: P(path, 'remove'), recursive: recursive ? 1 : 0 }, null, 'remove'); },
      rename(from, to) { sreq(s.t, 'move', { p: P(from, 'rename'), to: P(to, 'rename') }, null, 'rename'); },
      truncate(path, n) { sreq(s.t, 'truncate', { p: P(path, 'truncate'), n }, null, 'truncate'); },
      flush(path) { sreq(s.t, 'fsync', { p: P(path, 'flush') }, null, 'flush'); },
      // a sync access handle; 'readwrite-unsafe' by default, so the same
      // file can be open more than once (as POSIX code expects)
      open(path, { create = false, mode = 'readwrite-unsafe' } = {}) {
        const o = sreq(s.t, 'open', { p: P(path, 'open'), mode, create: create ? 1 : 0 }, null, 'open');
        return new FileSystemSyncAccessHandle(s.t, o.f, mode === 'read-only');
      },
      readFile(path) {
        const x = sreq(s.t, 'read', { p: P(path, 'readFile') }, null, 'readFile', 'GET', true);
        return new Uint8Array(x.response);
      },
      writeFile(path, data) {
        const h = this.open(path, { create: true, mode: 'readwrite-unsafe' });
        try {
          const v = typeof data === 'string' ? new TextEncoder().encode(data) : u8(data, 'writeFile');
          h.truncate(0);
          h.write(v, { at: 0 });
        } finally { h.close(); }
      },
    };
  }

  // FileSystemObserver, as Chromium's (WICG explainer): the launcher watches
  // (FSEvents / ReadDirectoryChangesW / inotify) and pushes records into
  // this page. type 'unknown' means events were dropped: rescan. Page only.
  const watches = new Map(); // launcher watch id -> { obs, root, s, cb }
  if (call && !inWorker) {
    Object.defineProperty(globalThis, '__tinyFilesWatch', {
      configurable: true,
      value: (id, recs) => {
        const w = watches.get(id);
        if (!w) return;
        const out = recs.map((r) => {
          const rel = r.path.join('/');
          const changed = !rel ? w.root
            : mk({ ...w.s, p: join(w.s.p, rel), name: r.path[r.path.length - 1], kind: r.kind });
          return {
            root: w.root, changedHandle: changed, relativePathComponents: r.path,
            relativePathMovedFrom: r.from ?? null, type: r.type,
          };
        });
        try { w.cb(out, w.obs); } catch (e) { setTimeout(() => { throw e; }); }
      },
    });
  }
  class FileSystemObserver {
    #cb; #ids = new Map(); // handle -> watch id
    constructor(callback) {
      if (typeof callback !== 'function') throw new TypeError('FileSystemObserver: a callback is required');
      this.#cb = callback;
    }
    async observe(handle, { recursive = false } = {}) {
      if (!call || inWorker) throw new DOMException('FileSystemObserver: only in the page for now', 'NotSupportedError');
      if (!(handle instanceof FileSystemHandle)) throw new TypeError('observe: not a tiny.files handle');
      this.unobserve(handle);
      const s = { ...handle[H] };
      const { w } = await areq(s.t, 'watch', { p: s.p, recursive: recursive ? 1 : 0 }, null, 'observe');
      this.#ids.set(handle, w);
      watches.set(w, { obs: this, root: handle, s, cb: this.#cb });
    }
    unobserve(handle) {
      const w = this.#ids.get(handle);
      if (!w) return;
      this.#ids.delete(handle);
      const s = watches.get(w)?.s;
      watches.delete(w);
      if (s) areq(s.t, 'unwatch', { w }, null, 'unobserve').catch(() => {});
    }
    disconnect() { for (const h of [...this.#ids.keys()]) this.unobserve(h); }
  }

  // --- where handles come from ---------------------------------------------
  // The app's own folder (<app data>/files): navigator.storage.getDirectory()
  // for real files. Page and Worker alike; the launcher grants it directly.
  let appDir = null;
  const getDirectory = () => (appDir ??= Promise.all([areq('', 'appdir', {}, null, 'getDirectory'), warmChan()])
    .then(([g]) => mk({ t: g.t, p: '', name: g.name, kind: 'directory', write: g.write }))
    .catch((e) => { appDir = null; throw e; }));

  const pageOnly = (what) => {
    if (!call) throw new DOMException(`${what}: only in the page (pass handles to Workers with tiny.files.forWorker)`, 'NotSupportedError');
    if (!appPage()) throw unsupported();
  };
  // picker types, either the standard [{ description, accept: { mime: ['.ext'] } }]
  // or tinyjs's ['md', 'txt'], -> extensions
  const extsOf = (types) => {
    const out = [];
    for (const t of Array.isArray(types) ? types : []) {
      if (typeof t === 'string') out.push(t);
      else if (t && t.accept) for (const v of Object.values(t.accept)) out.push(...[].concat(v));
    }
    return out.map((e) => String(e).replace(/^\./, '')).filter(Boolean);
  };
  const picked = async (list, what) => {
    if (!list) throw new DOMException(`${what}: the user aborted a request.`, 'AbortError');
    await warmChan();
    return list.map((g) => mk({ t: g.t, p: '', name: g.name, kind: g.kind, write: g.write }));
  };
  async function showOpenFilePicker({ multiple = false, types, mode = 'read' } = {}) {
    pageOnly('showOpenFilePicker');
    return picked(await call('files.pick', { kind: 'open', multiple, types: extsOf(types), mode }), 'showOpenFilePicker');
  }
  async function showSaveFilePicker({ suggestedName, types } = {}) {
    pageOnly('showSaveFilePicker');
    return (await picked(await call('files.pick', { kind: 'save', types: extsOf(types), name: suggestedName }), 'showSaveFilePicker'))[0];
  }
  async function showDirectoryPicker({ mode = 'read' } = {}) {
    pageOnly('showDirectoryPicker');
    return (await picked(await call('files.pick', { kind: 'directory', mode }), 'showDirectoryPicker'))[0];
  }
  // A path from tiny.win.onDrop / open-files: only those, so a page can't
  // turn an arbitrary path into a grant.
  async function fromDrop(path, { mode = 'read' } = {}) {
    pageOnly('fromDrop');
    let g;
    try { g = await call('files.fromDrop', { path, mode }); }
    catch (e) { throw new DOMException(`fromDrop: ${e?.message ?? e}`, 'NotAllowedError'); }
    return (await picked([g], 'fromDrop'))[0];
  }
  // A token from the backend's app.files.grant(win, path, opts).
  async function fromGrant(t) {
    const [i] = await Promise.all([areq(String(t), 'info', {}, null, 'fromGrant'), warmChan()]);
    return mk({ t: String(t), p: '', name: i.name, kind: i.kind, write: i.write });
  }
  // Handles lose their class through postMessage; send this instead and
  // rebuild with files.fromMessage(msg) in the Worker. `transfer` is for
  // postMessage's second argument: on Windows it carries the page's ready
  // channel (each message takes one; the next is made in the background).
  function forWorker(h) {
    if (!(h instanceof FileSystemHandle)) throw new TypeError('forWorker: not a tiny.files handle');
    const m = { __tinyFiles: 1, s: { ...h[H] }, transfer: [] };
    if (chanReady && chanReady.buf.byteLength) {
      m.ch = chanReady;
      m.transfer.push(chanReady.buf);
      chanReady = null;
      warmChan();
    }
    return m;
  }
  function fromMessage(m) {
    if (!m || m.__tinyFiles !== 1 || !m.s) throw new TypeError('fromMessage: not a tiny.files.forWorker() message');
    if (m.ch) useChan(m.ch);
    return mk(m.s);
  }

  // Opt-in: the standard names on globalThis (and navigator.storage), so
  // code written for the browser's API (SQLite WASM opfs-sahpool, DuckDB,
  // mp4-muxer, zip.js, browser-fs-access) runs on real files unchanged.
  function install() {
    const g = globalThis;
    const set = (o, k, v) => Object.defineProperty(o, k, { value: v, writable: true, configurable: true });
    set(g, 'FileSystemHandle', FileSystemHandle);
    set(g, 'FileSystemFileHandle', FileSystemFileHandle);
    set(g, 'FileSystemDirectoryHandle', FileSystemDirectoryHandle);
    set(g, 'FileSystemWritableFileStream', FileSystemWritableFileStream);
    set(g, 'FileSystemSyncAccessHandle', FileSystemSyncAccessHandle);
    if (!inWorker) {
      set(g, 'FileSystemObserver', FileSystemObserver);
      set(g, 'showOpenFilePicker', showOpenFilePicker);
      set(g, 'showSaveFilePicker', showSaveFilePicker);
      set(g, 'showDirectoryPicker', showDirectoryPicker);
    }
    if (g.navigator) {
      // missing where the scheme isn't counted as secure: make one
      if (!g.navigator.storage) Object.defineProperty(g.navigator, 'storage', { value: {}, configurable: true });
      // on the prototype: WebKit can collect navigator.storage's wrapper
      // and make a new one, which drops a property set on the instance
      // (seen in a Worker: gone after sqlite-wasm's init)
      const sm = g.navigator.storage;
      const proto = Object.getPrototypeOf(sm);
      set(proto && proto !== Object.prototype ? proto : sm, 'getDirectory', getDirectory);
    }
  }

  return {
    getDirectory, showOpenFilePicker, showSaveFilePicker, showDirectoryPicker,
    fromDrop, fromGrant, forWorker, fromMessage, syncDirectory, install,
    FileSystemHandle, FileSystemFileHandle, FileSystemDirectoryHandle,
    FileSystemWritableFileStream, FileSystemSyncAccessHandle, FileSystemObserver,
  };
};
