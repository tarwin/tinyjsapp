// SPIKE(file-handles): the page side of the Windows shared-buffer transport
// (launcher-win.cc, spike_sb_thread). Synchronous: writes a request into the
// buffer, bumps REQ, spins on RESP. Works in the page or, if the buffer can be
// transferred there, in a Worker. Layout is in the launcher's comment.
const REQ = 0, RESP = 16, METHOD = 32, QLEN = 33, BLEN = 34, OUTLEN = 48, OUTBYTES = 49; // Int32 indexes
const QUERY = 256, DATA = 4096;
const METHODS = { GET: 0, PUT: 1, POST: 2 };

// Main thread only: ask the launcher for a buffer and wait for it to arrive.
export function getSharedBuffer(mb = 64, timeoutMs = 5000) {
  return new Promise((resolve, reject) => {
    const wv = globalThis.chrome?.webview;
    if (!wv) return reject(new Error('no chrome.webview'));
    const to = setTimeout(() => reject(new Error('no sharedbufferreceived within ' + timeoutMs + ' ms')), timeoutMs);
    const on = (e) => {
      if (e.additionalData?.spike !== 'sb') return;
      wv.removeEventListener('sharedbufferreceived', on);
      clearTimeout(to);
      resolve(e.getBuffer());
    };
    wv.addEventListener('sharedbufferreceived', on);
    fetch('/__tiny/spike/sb?mb=' + mb).then((r) => r.json()).then((r) => {
      if (r.err) { clearTimeout(to); reject(new Error(r.err)); }
    }, (e) => { clearTimeout(to); reject(e); });
  });
}

export class SBClient {
  constructor(ab) {
    this.ab = ab;
    this.i32 = new Int32Array(ab, 0, DATA / 4);
    this.u8 = new Uint8Array(ab);
    this.cap = ab.byteLength - DATA;
    this.seq = Atomics.load(this.i32, REQ);
    this.enc = new TextEncoder();
    this.dec = new TextDecoder();
  }
  // relq = "<rel path under the spike dir>?<query>". body: Uint8Array or null.
  // Returns the result length; the result is at data(n) until the next call.
  call(method, relq, body = null, timeoutMs = 10000) {
    const r = this.enc.encodeInto(relq, this.u8.subarray(QUERY, DATA));
    if (r.read < relq.length) throw new Error('query too long');
    if (body) {
      if (body.length > this.cap) throw new Error('body larger than the buffer');
      this.u8.set(body, DATA);
    }
    const i = this.i32;
    i[METHOD] = METHODS[method];
    i[QLEN] = r.written;
    i[BLEN] = body ? body.length : 0;
    const seq = (this.seq + 1) | 0;
    this.seq = seq;
    Atomics.store(i, REQ, seq);
    let k = 0;
    const t0 = performance.now();
    while (Atomics.load(i, RESP) !== seq) {
      if ((++k & 0xffff) === 0 && performance.now() - t0 > timeoutMs) throw new Error('shared buffer: no answer');
    }
    this.lastBytes = i[OUTBYTES] === 1;
    return i[OUTLEN];
  }
  data(n) { return this.u8.subarray(DATA, DATA + n); }
  json(method, relq, body = null) {
    const n = this.call(method, relq, body);
    return JSON.parse(this.dec.decode(this.data(n)));
  }
}
