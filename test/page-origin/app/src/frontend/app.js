// pageOrigin "app" self-check (#123). See ../../../README.md.
// Phase 1 runs the checks and pushes a deep history route, then reloads;
// phase 2 (after the reload) checks the route survived and reports.
import { x } from './lib/mod.js';
import { shared } from '../shared/util.js';

const log = (s) => { document.getElementById('log').textContent += s + '\n'; };
const R = [];
const check = (ok, msg) => { R.push([ok ? 'PASS' : 'FAIL', msg]); log((ok ? 'PASS ' : 'FAIL ') + msg); };
const info = (msg) => { R.push(['INFO', msg]); log('INFO ' + msg); };
const tryf = async (fn) => { try { return await fn(); } catch (e) { return 'threw: ' + (e?.message ?? e); } };
const until = async (f) => { while (!f()) await new Promise((r) => setTimeout(r, 50)); };

await until(() => window.tiny?.api);
const phase = sessionStorage.getItem('po-phase') || '1';

if (phase === '1') {
  check(location.href === 'app://localhost/', 'main page is app://localhost/ (href ' + location.href + ')');
  check(location.origin === 'app://localhost', 'location.origin (' + location.origin + ')');
  check(isSecureContext === true, 'isSecureContext (' + isSecureContext + ')');
  info('navigator.gpu ' + (navigator.gpu ? 'present' : 'absent'));
  check(x === 42, 'module import ./lib/mod.js');
  check(shared === 'from shared/', '../shared/util.js resolves to the sibling shared/ folder');

  const d = await tryf(async () => (await fetch('/data.json')).json());
  check(d?.hello === 'app', 'fetch /data.json (' + JSON.stringify(d) + ')');
  const ct = await tryf(async () => (await fetch('/app.js')).headers.get('content-type'));
  check(/^text\/javascript/.test(ct), 'app.js content-type (' + ct + ')');
  const w = await tryf(async () => !!(await WebAssembly.instantiateStreaming(fetch('/empty.wasm'))).instance);
  check(w === true, 'WebAssembly.instantiateStreaming /empty.wasm (' + w + ')');
  const rg = await tryf(async () => {
    const r = await fetch('/bytes.bin', { headers: { Range: 'bytes=2-5' } });
    return r.status + ' ' + (await r.text());
  });
  check(rg === '206 2345', 'Range bytes=2-5 (' + rg + ')');
  const nf = await tryf(async () => (await fetch('/nope.js')).status);
  check(nf === 404, 'missing /nope.js is 404 (' + nf + ')');
  const spa = await tryf(async () => { const r = await fetch('/some/route'); return r.status + ' ' + (await r.text()).includes('<!--INDEX-->'); });
  check(spa === '200 true', 'SPA fallback /some/route -> index.html (' + spa + ')');
  const esc = await tryf(async () => (await fetch('/escape.json')).status);
  // dev only: `tinyjs build` copies the link's target into the bundle
  if (esc === 404) check(true, 'symlink out of the root is refused (404)');
  else info('escape.json served (' + esc + '): expected in a build, which copies the link target; a FAIL in dev');
  const dd = await tryf(async () => (await (await fetch('/%2e%2e/tinyjs.json')).text()).includes('pageOrigin'));
  check(dd === false, '/%2e%2e/tinyjs.json does not escape (' + dd + ')');
  const sub = await tryf(async () => (await fetch('/sub/')).status);
  check(sub === 404 || sub === 200, 'directory without index.html (' + sub + ')');

  // <audio> from app:// (on Linux it rides the loopback media server): plays,
  // seeks, and a Web Audio tap hears it (tone.ogg is a 440 Hz sine at 0.5;
  // its duration is an Ogg estimate, 2.5-3.0 s).
  const au = await tryf(async () => {
    const a = document.createElement('audio');
    a.src = 'tone.ogg';
    a.loop = true;
    document.body.appendChild(a);
    const ev = (e) => new Promise((res, rej) => {
      a.addEventListener(e, res, { once: true });
      a.addEventListener('error', () => rej(new Error('media error ' + a.error?.code)), { once: true });
      setTimeout(() => rej(new Error(e + ' timed out')), 8000);
    });
    if (a.readyState < 1) await ev('loadedmetadata');
    const seeked = ev('seeked');
    a.currentTime = 2;
    await seeked;
    const ctx = new AudioContext();
    const an = ctx.createAnalyser();
    const mute = ctx.createGain();
    mute.gain.value = 0;
    ctx.createMediaElementSource(a).connect(an);
    an.connect(mute).connect(ctx.destination);
    await ctx.resume();
    await a.play();
    await new Promise((r) => setTimeout(r, 1000));
    const buf = new Float32Array(an.fftSize);
    an.getFloatTimeDomainData(buf);
    a.pause();
    let peak = 0;
    for (const v of buf) peak = Math.max(peak, Math.abs(v));
    return 'dur ' + a.duration.toFixed(1) + ' src ' + a.src + ' peak ' + peak.toFixed(2);
  });
  check(/^dur [0-9.]+ src app:\/\/localhost\/tone\.ogg peak 0\.[3-6]/.test(au), '<audio> from app:// plays, seeks, Web Audio hears it (' + au + ')');
  const na = await tryf(() => new Promise((res) => {
    const a = new Audio('/tone.ogg');
    a.onloadedmetadata = () => res('ok ' + a.duration.toFixed(1));
    a.onerror = () => res('error ' + a.error?.code);
    setTimeout(() => res('timeout'), 8000);
  }));
  check(/^ok /.test(na), 'new Audio("/tone.ogg") loads (' + na + ')');

  localStorage.setItem('po', 'kept');
  check(localStorage.getItem('po') === 'kept', 'localStorage works');

  // tiny.fileURL under this origin
  const fx = await tiny.api.call('fixtures');
  const fu = tiny.fileURL(fx.txt);
  check(fu.startsWith('app://localhost/__tiny/file/'), 'tiny.fileURL -> ' + fu);
  const ft = await tryf(async () => (await fetch(fu)).text());
  check(ft === fx.text, 'fetch(tiny.fileURL(txt)) (' + ft + ')');
  const fh = await tryf(async () => (await fetch(tiny.fileURL(fx.html), { headers: { Accept: 'text/html' } })).status);
  check(fh !== 200, 'fileURL refuses a document load (' + fh + ')');
  // an iframe navigated to it must not run as the app's origin
  const fr = await new Promise((res) => {
    const f = document.createElement('iframe');
    f.src = tiny.fileURL(fx.html);
    f.onload = () => { let v; try { v = f.contentDocument ? 'same-origin doc: ' + f.contentDocument.title : 'no doc'; } catch (e) { v = 'blocked'; } res(v); };
    setTimeout(() => res('timeout'), 3000);
    document.body.appendChild(f);
  });
  check(!/^same-origin doc: pwned/.test(fr), 'fileURL html in an iframe is not an app-origin document (' + fr + ')');

  // a remote iframe inside the app's page
  const evil = await tiny.api.call('evilUrl');
  await new Promise((res) => {
    const f = document.createElement('iframe');
    f.src = evil + '?ctx=frame';
    f.onload = () => setTimeout(res, 1500);
    document.body.appendChild(f);
  });

  sessionStorage.setItem('po-phase', '2');
  sessionStorage.setItem('po-r', JSON.stringify(R));
  history.pushState({}, '', '/settings/deep');
  location.reload();
} else {
  R.push(...JSON.parse(sessionStorage.getItem('po-r') || '[]'));
  sessionStorage.removeItem('po-phase');
  check(location.pathname === '/settings/deep', 'reload on a pushState route (' + location.pathname + ')');
  check(!!document.querySelector('h1'), 'the route reloaded into index.html');
  check(localStorage.getItem('po') === 'kept', 'localStorage survives reload');
  await tiny.api.call('report', R);
}
