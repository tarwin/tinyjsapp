// Cross-origin reads from a file:// page against a loopback http server that
// sends NO CORS headers (#99). allowUniversalAccessFromFileURLs decides some
// of these; run.sh prints which ones each launcher allows.
const BASE = 'http://127.0.0.1:8766/';
const t = (p, ms = 3000) => Promise.race([p, new Promise((_, j) => setTimeout(() => j('timeout'), ms))]);
const checks = {
  async fetch() { return 'ok ' + (await (await fetch(BASE + 'probe.txt')).text()).length; },
  async xhr() {
    return t(new Promise((res, rej) => {
      const x = new XMLHttpRequest();
      x.open('GET', BASE + 'probe.txt');
      x.onload = () => res('ok ' + x.responseText.length);
      x.onerror = () => rej('error event');
      x.send();
    }));
  },
  async iframe() {
    const f = document.createElement('iframe');
    f.src = BASE + 'probe.html';
    document.body.appendChild(f);
    await t(new Promise((r) => (f.onload = r)));
    return 'ok ' + f.contentDocument.body.textContent.trim();
  },
  async canvas() {
    const img = new Image();
    img.src = BASE + 'probe.png';
    await t(new Promise((r, j) => ((img.onload = r), (img.onerror = () => j('img error')))));
    const c = document.createElement('canvas');
    c.width = c.height = 1;
    const g = c.getContext('2d');
    g.drawImage(img, 0, 0);
    return 'ok ' + g.getImageData(0, 0, 1, 1).data.join(',');
  },
  async local() { return 'ok ' + (await (await fetch('probe.js')).text()).length; },
};
window.probe = async (who) => {
  const res = {};
  for (const [k, f] of Object.entries(checks)) {
    try { res[k] = await f(); } catch (e) { res[k] = 'err ' + (e && e.message || e); }
  }
  await tiny.api.call('report', { who, res });
};
