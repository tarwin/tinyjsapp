// SPIKE(file-handles): synchronous XHR from a dedicated Worker — the blocking
// I/O Emscripten's filesystem needs — against app:// and the loopback server.
self.onmessage = (e) => {
  const { loop, tok, offs, PAGE, FILE } = e.data;
  const R = [];
  const line = (k, m) => { R.push([k, m]); self.postMessage({ line: [k, m] }); };
  line('INFO', `worker crossOriginIsolated ${self.crossOriginIsolated} SAB ${typeof SharedArrayBuffer} Atomics.wait ${typeof Atomics?.wait}`);
  const urls = {
    app: (name, q = '') => `/__tiny/spike/f/${name}${q ? '?' + q.slice(1) : ''}`,
    loop: (name, q = '') => `${loop}/${name}?t=${tok}${q}`,
  };
  const xhr = (method, url, { body, range, at, bin } = {}) => {
    const x = new XMLHttpRequest();
    x.open(method, url, false); // synchronous
    x.timeout = 10000; // allowed for sync XHR in workers
    if (bin) x.responseType = 'arraybuffer';
    if (range) x.setRequestHeader('Range', range);
    if (at !== undefined) x.setRequestHeader('X-At', String(at));
    x.send(body ?? null);
    if (x.status >= 300 && x.status !== 206) throw new Error(`${method} ${x.status}`);
    return bin ? new Uint8Array(x.response) : x.responseText;
  };
  for (const t of ['app', 'loop']) {
    const name = `sync-${t}.bin`;
    const U = urls[t];
    line('STEP', `worker sync ${t}`);
    try {
      xhr('POST', U(name, `&op=truncate&n=${FILE}`));
      const pg = new Uint8Array(PAGE).fill(0x5a);
      let t0 = performance.now();
      for (const o of offs) {
        if (t === 'app') xhr('PUT', U(name), { body: pg, at: o });
        else xhr('PUT', U(name, `&at=${o}`), { body: pg });
      }
      const w = performance.now() - t0;
      t0 = performance.now();
      let bad = 0;
      for (const o of offs) {
        const b = xhr('GET', U(name), { range: `bytes=${o}-${o + PAGE - 1}`, bin: true });
        if (b.length !== PAGE || b[17] !== 0x5a) bad++;
      }
      const r = performance.now() - t0;
      line(bad === 0 ? 'PASS' : 'FAIL',
        `pages ${t} worker sync XHR: ${(offs.length / (w / 1000)).toFixed(0)} writes/s, ${(offs.length / (r / 1000)).toFixed(0)} reads/s (${bad} bad)`);
    } catch (err) {
      line('FAIL', `pages ${t} worker sync XHR: threw ${err.message}`);
    }
  }
  self.postMessage(R);
};
