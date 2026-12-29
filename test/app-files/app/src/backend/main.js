// Driven by ../../run.js: writes down what the app could reach, then does what
// AF_DO says.
import { shared } from '../shared/words.js';

// While the module loads, before createApp
let early;
try { localStorage.setItem('early', 'yes'); early = localStorage.getItem('early'); } catch (e) { early = String(e); }

let app, version;
let first = null, other = null;
const errors = [];
export function onError(err) { errors.push(err.message); }
async function report(page) {
  ({ version } = await app.info());
  // Any network use has txiki write ~/.tjs/cookies.txt
  const s = tjs.serve({ port: 0, listenIp: '127.0.0.1', fetch: (req) => new Response('hi ' + (req.headers.get('cookie') ?? 'nobody'),
    { headers: { 'set-cookie': 'who=appfiles; Path=/; Max-Age=86400' } }) });
  const get = async () => (await fetch(`http://127.0.0.1:${s.port}/`, { credentials: 'include' })).text();
  const web = [await get(), await get()];
  const runs = Number(localStorage.getItem('runs') ?? 0) + 1;
  localStorage.setItem('runs', String(runs));
  await tjs.writeFile(tjs.env.AF_OUT + '.part', new TextEncoder().encode(JSON.stringify({
    version, shared, web, theirs: localStorage.getItem('theirs'), early, runs, page, other, errors, pid: tjs.pid,
    lazy: (await import('./lazy.js')).default,
    dir: import.meta.dirname, home: tjs.env.TJS_HOME ?? null, data: app.paths().data, exe: tjs.exePath,
  })));
  await tjs.rename(tjs.env.AF_OUT + '.part', tjs.env.AF_OUT);
  // Only the version the test started; the one it updates to just quits.
  if (tjs.env.AF_DO === 'update' && version === '1.0.0') {
    try { await app.update.install(); } catch (e) { await tjs.writeFile(tjs.env.AF_OUT + '.error', new TextEncoder().encode(String(e))); app.quit(); }
  } else if (tjs.env.AF_DO === 'stay' || tjs.env.AF_DO === 'update') {
    setInterval(() => tjs.stat(tjs.env.AF_OUT + '.quit').then(() => app.quit(), () => {}), 200);
  } else app.quit();
}
export const api = {
  first: async (page) => { first = page; await app.win.open('other', { page: 'other.html', size: '300x160' }); return true; },
  second: async (o) => { other = o; report(first); return true; },
};
export function init(a) { app = a; }
