// app.oauth in a built app, with the real browser: builds ./app, which signs in
// to a pretend service three times. Your browser opens a tab for each one;
// nothing to click. The app registers tinyjs-oauth-test:// links.
//   bin/tjs run test/oauth/run.js        (on Windows with the script's full path)
// The headless half is check.js.
const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform);
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (test, ms = 60000) => { for (const t = Date.now(); Date.now() - t < ms;) { const v = await test(); if (v) return v; await sleep(100); } return null; };
const run = async (argv, o = {}) => { const p = tjs.spawn(argv, { stdin: 'ignore', stdout: 'ignore', stderr: 'inherit', ...o }); return p.wait(); };

const asked = [], tokens = [];
const server = tjs.serve({ listenIp: '127.0.0.1', port: 0, fetch: async (req) => {
  const u = new URL(req.url);
  if (u.pathname === '/token') {
    const f = Object.fromEntries(new URLSearchParams(await req.text()));
    tokens.push(f);
    return Response.json({ access_token: 'token for ' + f.code, expires_in: 60, refresh_token: 'r' });
  }
  if (u.pathname !== '/auth') return new Response('', { status: 404 });
  const q = Object.fromEntries(u.searchParams);
  asked.push(q);
  // The service sends the browser back at once. For a link to the app a browser
  // would ask first, so there we open it ourselves.
  if (!q.redirect_uri.startsWith('http')) return new Response('<h1>Pretend sign-in</h1>This tab can be closed.', { headers: { 'content-type': 'text/html' } });
  return new Response('', { status: 302, headers: { location: `${q.redirect_uri}${/:\d+$/.test(q.redirect_uri) ? '/' : ''}?state=${q.state}&code=c${asked.length}` } });
} });
const base = { authorizeUrl: `http://127.0.0.1:${server.port}/auth`, tokenUrl: `http://127.0.0.1:${server.port}/token`, clientId: 'x', scopes: ['a', 'b'], timeout: 40000 };
const LINK = 'tinyjs-oauth-test://signed-in';
const jobs = [{ options: base }, { from: 'page', options: { ...base, redirect: 'http://localhost/cb' } }, { options: { ...base, redirect: LINK } }];

// macOS gives no links to an app in the temp folder
const dir = (await tjs.makeTempDir((IS_WIN || IS_LINUX ? tjs.tmpDir : root + 'test/oauth') + '/tinyjs-oauth-XXXXXX')).replace(/\\/g, '/'), app = dir + '/app', out = dir + '/out';
await tjs.makeDir(app + '/src/frontend', { recursive: true });
for (const f of ['tinyjs.json', 'src/main.js', 'src/frontend/index.html']) await tjs.writeFile(`${app}/${f}`, await tjs.readFile(`${root}test/oauth/app/${f}`));
const st = await run([native(root + 'bin/' + (IS_WIN ? 'tjs.exe' : 'tjs')), 'run', native(root + 'cli.js'), 'build'], { cwd: native(app), stderr: 'ignore' });
if (st.exit_status) throw new Error('build failed');
const mac = `${app}/dist/Sign-in test.app`;
const lsregister = '/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister';
if (!IS_WIN && !IS_LINUX) await run([lsregister, '-f', mac]);
const p = tjs.spawn([native(IS_WIN ? app + '/dist/oauthtest.exe' : IS_LINUX ? app + '/dist/oauthtest' : mac + '/Contents/MacOS/oauthtest')],
  { env: { ...tjs.env, OA_OUT: native(out), OA_JOBS: JSON.stringify(jobs) }, stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' });
const said = async () => { try { return dec.decode(await tjs.readFile(out)).split('\n').filter(Boolean).map((l) => JSON.parse(l)); } catch { return []; } };
const result = (n) => until(async () => (await said()).filter((o) => o.result)[n]?.result);
const open = (url) => run(IS_WIN ? ['rundll32', 'url.dll,FileProtocolHandler', url] : IS_LINUX ? ['xdg-open', url] : ['open', url]);

const one = await result(0);
check('the browser comes back to 127.0.0.1', one?.ok?.accessToken === 'token for c1' && /^http:\/\/127\.0\.0\.1:\d+$/.test(asked[0]?.redirect_uri), { one, asked });
const two = await result(1);
check('from a page, to localhost with a path', two?.ok?.accessToken === 'token for c2' && /^http:\/\/localhost:\d+\/cb$/.test(asked[1]?.redirect_uri), { two, asked });
const q = await until(() => asked[2]);
await open(`${LINK}?state=wrong&code=no`);
await sleep(2500);
await open(`${LINK}?state=${q?.state}&code=c%2F3`);
const three = await result(2);
check("a link to the app", three?.ok?.accessToken === 'token for c/3' && tokens.at(-1)?.redirect_uri === LINK, { three, tokens });
await sleep(1500);
const links = (await said()).filter((o) => o.hook || o.page).map((o) => o.hook ?? o.page);
check("  onOpenUrl and the page don't see it, but do see one that isn't ours", links.length === 2 && links.every((l) => l.includes('state=wrong')), links);
await tjs.writeFile(out + '.quit', enc.encode('x'));
await p.wait(); await sleep(1000);
// Leave no link registered to a folder that's gone
if (IS_WIN) await run(['reg', 'delete', 'HKCU\\Software\\Classes\\tinyjs-oauth-test', '/f']);
else if (IS_LINUX) await tjs.remove((tjs.env.XDG_DATA_HOME || tjs.homeDir + '/.local/share') + '/applications/app.tinyjs.test.oauth.desktop').catch(() => {});
else await run([lsregister, '-u', mac]);
await tjs.remove(dir, { recursive: true }).catch(() => {});
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
