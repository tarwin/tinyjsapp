// SPIKE(file-handles): can a WebView2 shared buffer be transferred to a
// Worker and still reach the launcher? Then the same 8 KB page bench there.
import { SBClient } from './sbclient.js';

self.onmessage = ({ data: { ab, offs, PAGE, FILE } }) => {
  const line = (k, m) => self.postMessage({ line: [k, m] });
  try {
    line('INFO', `worker got ${ab?.constructor?.name} of ${ab?.byteLength} bytes`);
    const sb = new SBClient(ab);
    const name = 'sb-worker-pages.bin';
    sb.json('POST', `${name}?op=create`); // throws if nobody answers
    const r = sb.json('POST', `${name}?op=truncate&n=${FILE}`);
    if (r.err) throw new Error('truncate ' + r.err);
    line('PASS', 'shared buffer transferred to a Worker still reaches the launcher');
    const pg = new Uint8Array(PAGE).fill(0x3c);
    let t0 = performance.now();
    for (const o of offs) sb.call('PUT', `${name}?at=${o}`, pg);
    const w = performance.now() - t0;
    t0 = performance.now();
    let bad = 0;
    for (const o of offs) {
      const n = sb.call('GET', `${name}?at=${o}&len=${PAGE}`);
      const b = sb.data(n);
      if (n !== PAGE || b[17] !== 0x3c) bad++;
    }
    const rd = performance.now() - t0;
    line(bad === 0 ? 'PASS' : 'FAIL',
      `pages sb worker: ${(offs.length / (w / 1000)).toFixed(0)} writes/s, ${(offs.length / (rd / 1000)).toFixed(0)} reads/s (${bad} bad)`);
  } catch (e) {
    line('FAIL', 'sb worker: ' + (e?.message ?? e));
  }
  self.postMessage({ end: true });
};
