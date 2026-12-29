// Built apps run from plain files in app-files/ and unpack nothing (#135), for
// real: builds ./app, starts it from awkward folders and as a portable app, and
// updates a copy built by an older tinyjs. Two small windows show for a moment
// each time; nothing to click.
//   bin/tjs run test/app-files/run.js [--old <folder of an unpacked release>]
//                                     [--also <folder to run a copy in>]
// On Windows give the script's full path. --also is for places like a network
// drive. The headless half is test/unpacked/check.js.
const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform);
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
const arg = (name) => { const i = tjs.args.indexOf(name); return i < 0 ? null : tjs.args[i + 1].replace(/\\/g, '/'); };
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const exists = (p) => tjs.stat(p).then(() => true, () => false);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const list = async (d) => { const out = []; try { for await (const e of await tjs.readDir(d)) out.push(e.name); } catch {} return out.sort(); };

async function copy(from, to) {
  await tjs.makeDir(to, { recursive: true });
  for await (const e of await tjs.readDir(from)) {
    if (e.name === '.build' || e.name === 'dist') continue;
    if (e.isDirectory) { await copy(from + '/' + e.name, to + '/' + e.name); continue; }
    await tjs.writeFile(to + '/' + e.name, await tjs.readFile(from + '/' + e.name));
    if (!IS_WIN && ((await tjs.stat(from + '/' + e.name)).mode & 0o111)) await tjs.chmod(to + '/' + e.name, 0o755);
  }
}
async function build(tool, app, command = 'build') {
  const p = tjs.spawn([native(tool + 'bin/' + (IS_WIN ? 'tjs.exe' : 'tjs')), 'run', native(tool + 'cli.js'), command],
    { cwd: native(app), stdin: 'ignore', stdout: 'pipe', stderr: 'inherit' });
  let out = '';
  for (const r = p.stdout.getReader(); ;) { const { value, done } = await r.read(); if (done) break; out += dec.decode(value, { stream: true }); }
  const st = await p.wait();
  if (st.exit_status) throw new Error(command + ' failed\n' + out);
  return out;
}

const dir = (await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-app-files-XXXXXX')).replace(/\\/g, '/');
const exe = 'appfiles' + (IS_WIN ? '.exe' : '');
let homes = 0;
// A home folder of its own, so what an app leaves there is easy to see
async function newHome() {
  const home = `${dir}/home${++homes}`;
  await tjs.makeDir(home + '/share', { recursive: true });
  // WebView2 won't start without these two
  if (IS_WIN) for (const d of ['Local', 'Roaming']) await tjs.makeDir(home + '/AppData/' + d, { recursive: true });
  return home;
}
// alone: as Explorer or an update starts it on Windows, with no input or output
async function start(where, home, what = 'quit', bin = exe, alone = false) {
  const out = `${dir}/out-${crypto.randomUUID()}.json`;
  const env = { ...tjs.env, HOME: home, USERPROFILE: native(home), APPDATA: native(home + '/AppData/Roaming'), XDG_DATA_HOME: home + '/share', AF_OUT: out, AF_DO: what };
  delete env.TJS_HOME;
  const at = Date.now();
  const p = alone ? tjs.spawn([native(where + '/launcher.exe'), '--spawn', native(where + '/' + bin)], { env, cwd: native(dir), stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' })
    : tjs.spawn([native(where + '/' + bin)], { env, cwd: native(dir), stdin: 'ignore', stdout: 'inherit', stderr: 'inherit' });
  const ended = p.wait();
  const next = async () => {
    for (let i = 0; i < 400; i++) {
      if (await exists(out)) { const r = JSON.parse(dec.decode(await tjs.readFile(out))); await tjs.remove(out); return { ...r, ms: Date.now() - at }; }
      if (await exists(out + '.error')) throw new Error(dec.decode(await tjs.readFile(out + '.error')));
      await sleep(100);
    }
    return null;
  };
  const first = await next();
  return { first, next, ended, quit: () => tjs.writeFile(out + '.quit', enc.encode('x')) };
}
const good = (r) => !!r && r.shared === 'shared ok' && r.lazy === 'lazy ok' && r.page.pic && r.page.css && r.page.lazy === 'page lazy ok' && r.other.css && r.early === 'yes' && r.web[1] === 'hi who=appfiles';
const dataOf = (home) => (IS_WIN ? home + '/AppData/Roaming' : IS_LINUX ? home + '/share' : home + '/Library/Application Support') + '/app.tinyjs.test.appfiles';
const same = (a, b) => a.replace(/\\/g, '/').toLowerCase() === b.replace(/\\/g, '/').toLowerCase();

// The test app, with a file whose name an English Windows' tar.exe can't write
// (runtime/zip-names.js). Named here, as the release archives carry test/ too.
async function testApp(to) {
  await copy(root + 'test/app-files/app', to);
  const page = to + '/src/frontend/index.html', pics = to + '/src/frontend/pics & more/';
  await tjs.rename(pics + 'pic.png', pics + '図 ü.png');
  await tjs.writeFile(page, enc.encode(dec.decode(await tjs.readFile(page)).replace('/pic.png', '/' + encodeURIComponent('図 ü.png'))));
}
// ~/.tjs as another app left it, when every app shared the one: a key in
// localStorage.db, and a login for the address the test app talks to.
const LOGIN = '# Netscape HTTP Cookie File\n127.0.0.1\tTRUE\t/\tFALSE\t0\twho\tanother app\n';
async function sharedHome() {
  const home = await newHome(), script = dir + '/theirs.js';
  await tjs.writeFile(script, enc.encode("localStorage.setItem('theirs', 'kept')"));
  const env = { ...tjs.env, HOME: home, USERPROFILE: native(home) };
  delete env.TJS_HOME;
  await tjs.spawn([tjs.exePath, 'run', native(script)], { env, stdin: 'ignore', stdout: 'inherit', stderr: 'inherit' }).wait();
  await tjs.writeFile(home + '/.tjs/cookies.txt', enc.encode(LOGIN));
  return home;
}
const read = (p) => tjs.readFile(p).then((b) => dec.decode(b), () => null);
const ours = async (folder) => /\twho\tappfiles/.test(await read(folder + '/cookies.txt') ?? '');
const app = dir + '/app';
await testApp(app);
await build(root, app);
check('the build has app-files/ and an exe with nothing in it to unpack', (await list(app + '/dist/app-files')).includes('entry.js') &&
  !(await (await import('../../runtime/unpacked.js')).buildIdOf(app + '/dist/' + exe)), await list(app + '/dist'));

// 1. Folders with every kind of name
const places = ['plain', 'a b #1 100% é (x) & 日本'];
if (!IS_WIN) places.push("it's \"quoted\" ?x=1");
for (const name of places) {
  const where = `${dir}/${name}/App`, home = await newHome();
  await copy(app + '/dist', where);
  const { first: r, ended } = await start(where, home);
  await ended;
  check(`starts from "${name}", with its pages, modules and images`, good(r), r);
  check('  its files are used where they are', same(r?.dir ?? '', await tjs.realPath(where + '/app-files/src/backend').catch(() => where + '/app-files/src')) || (r?.dir ?? '').includes('app-files'), r?.dir);
  check('  the backend\'s localStorage is in the app\'s data folder', same(r?.home ?? '', dataOf(home)) && await exists(dataOf(home) + '/localStorage.db'), [r?.home, await list(dataOf(home))]);
  check('  no copy in the home folder', !(await exists(home + '/.tjs/tpk_cache')), await list(home + '/.tjs'));
  check('  and so are its cookies, with none in the shared file', await ours(dataOf(home)) && !(await read(home + '/.tjs/cookies.txt'))?.includes('who'), [await read(dataOf(home) + '/cookies.txt'), await read(home + '/.tjs/cookies.txt')]);
  const again = await start(where, home);
  await again.ended;
  check('  cookies are still there the next time', again.first?.web[0] === 'hi who=appfiles', again.first?.web);
  check('  localStorage is still there the next time', again.first?.runs === 2, again.first?.runs);
  if (IS_WIN) {
    const { first: x } = await start(where, home, 'quit', exe, true);
    await sleep(2000);   // it isn't ours to wait for
    check('  opened from Explorer: the same', good(x) && x.runs === 3 && x.web[0] === 'hi who=appfiles' && !(await read(home + '/.tjs/cookies.txt'))?.includes('who'), x);
  }
}
if (!IS_WIN && !IS_LINUX) {
  // Its files were always plain ones, but a # or % in the path lost them (0.85.0)
  const where = `${dir}/apps #2 50%`;
  await tjs.makeDir(where);
  await tjs.spawn(['/bin/cp', '-R', app + '/dist/App Files Test.app', where]).wait();
  const home = await sharedHome(), bin = 'App Files Test.app/Contents/MacOS/' + exe;
  const { first: r, ended } = await start(where, home, 'quit', bin);
  await ended;
  check('the .app starts from a folder with # and %', good(r), r);
  check('  its localStorage and cookies are in its data folder', same(r?.home ?? '', dataOf(home)) && await exists(dataOf(home) + '/localStorage.db') && await ours(dataOf(home)), [r?.home, await list(dataOf(home))]);
  check('  it has what the shared localStorage held', r?.theirs === 'kept', r?.theirs);
  check('  but not another app\'s login', r?.web[0] === 'hi nobody' && await read(home + '/.tjs/cookies.txt') === LOGIN, [r?.web, await read(home + '/.tjs/cookies.txt')]);
  const again = await start(where, home, 'quit', bin);
  await again.ended;
  check('  both are still there the next time', again.first?.runs === 2 && again.first.web[0] === 'hi who=appfiles', again.first);
  check('  the shared file is as it was', (await tjs.stat(home + '/.tjs/localStorage.db')).size > 0 && (await list(home + '/.tjs')).length === 2, await list(home + '/.tjs'));
  const data = where + '/App Files Test Data', other = await sharedHome();
  await tjs.makeDir(data);
  const portable = await start(where, other, 'quit', bin);
  await portable.ended;
  check('  portable: both are in its folder, without what other apps saved', good(portable.first) && await exists(data + '/localStorage.db') && await ours(data) && portable.first.theirs === null &&
    !(await exists(dataOf(other) + '/localStorage.db')), [portable.first, await list(data), await list(dataOf(other))]);
}
const also = arg('--also');
if (also) {
  const where = also + '/tinyjs-app-files-check';
  await copy(app + '/dist', where);
  const { first: r, ended } = await start(where, await newHome());
  await ended;
  check(`starts from ${also}`, good(r), r);
  await tjs.remove(where, { recursive: true });
}

// 2. Portable: nothing at all outside the app's own folders
if (IS_WIN || IS_LINUX) {
  const where = dir + '/stick/App', home = await newHome(), data = IS_WIN ? where + '/data' : dir + '/stick/App Files Test Data';
  await copy(app + '/dist', where);
  await tjs.makeDir(data);
  // An older version of this very app left a copy, and another program too
  const old = 'a'.repeat(32), other = 'b'.repeat(32);
  for (const [id, entry] of [[old, `import { createApp } from './bridge.js';\n\n  id: "app.tinyjs.test.appfiles",\n`], [other, 'hello()']]) {
    await tjs.makeDir(`${home}/.tjs/tpk_cache/${id}`, { recursive: true });
    await tjs.writeFile(`${home}/.tjs/tpk_cache/${id}/entry.js`, enc.encode(entry));
  }
  const run = await start(where, home, 'stay');
  check('portable: starts', good(run.first), run.first);
  check('  localStorage and cookies are in its data folder', await exists(data + '/localStorage.db') && await ours(data), await list(data));
  for (let i = 0; i < 150 && await exists(`${home}/.tjs/tpk_cache/${old}`); i++) await sleep(100);
  check('  clears what its older versions unpacked, and only that', !(await exists(`${home}/.tjs/tpk_cache/${old}`)) && await exists(`${home}/.tjs/tpk_cache/${other}`), await list(home + '/.tjs/tpk_cache'));
  await run.quit(); await run.ended;
  const empty = await newHome(), again = await start(where, empty, 'stay');
  await sleep(10000);
  await again.quit(); await again.ended;
  check('  leaves nothing in the home folder', !(await list(empty + '/.tjs')).length && !(await list(empty + '/AppData/Roaming')).length && !(await list(empty + '/share')).length,
    [await list(empty), await list(empty + '/.tjs'), await list(empty + '/AppData/Roaming'), await list(empty + '/share')]);
}

// 3. Files missing: an exit code, not a hang. On Windows a message box says it,
//    so there it's for a person to look at.
if (!IS_WIN) {
  const where = dir + '/broken';
  await copy(app + '/dist', where);
  await tjs.remove(where + '/app-files', { recursive: true });
  const st = await tjs.spawn([where + '/' + exe], { stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' }).wait();
  check('without app-files/ it says so and exits', st.exit_status === 1, st);
}

// 4. A copy built by an older tinyjs updates itself to one built by this one
const oldTool = arg('--old');
if (oldTool && (IS_WIN || IS_LINUX)) {
  const server = tjs.serve({ listenIp: '127.0.0.1', port: 0, fetch: async (req) => {
    const f = `${dir}/new/dist/publish/${decodeURIComponent(new URL(req.url).pathname.slice(1))}`;
    return (await exists(f)) ? new Response(await tjs.readFile(f)) : new Response('no', { status: 404 });
  } });
  const conf = (version) => enc.encode(JSON.stringify({ name: 'appfiles', title: 'App Files Test', id: 'app.tinyjs.test.appfiles', version, size: '420x260', icon: 'icon.png',
    update: { url: `http://127.0.0.1:${server.port}/manifest.json` } }));
  for (const [name, tool, version, cmd] of [['old', oldTool.replace(/\/?$/, '/'), '1.0.0', 'build'], ['new', root, '2.0.0', 'publish'], ['same', root, '1.0.0', 'build']]) {
    await testApp(`${dir}/${name}`);
    await tjs.writeFile(`${dir}/${name}/tinyjs.json`, conf(version));
    if (name === 'same') await tjs.writeFile(`${dir}/${name}/src/backend/dropped.js`, enc.encode('// not in 2.0.0'));
    await build(tool, `${dir}/${name}`, cmd);
  }
  for (const from of ['old', 'same']) {
    const where = `${dir}/installed-${from}/App`, home = await newHome();
    await copy(`${dir}/${from}/dist`, where);
    const run = await start(where, home, 'update');
    check(`update from ${from === 'old' ? 'an older tinyjs' : 'this tinyjs'}: 1.0.0 starts`, good(run.first) && run.first.version === '1.0.0', run.first);
    if (from === 'old') check('  (it unpacked itself, as they did)', (await list(home + '/.tjs/tpk_cache')).length === 1, await list(home + '/.tjs/tpk_cache'));
    const r = await run.next();
    check('  2.0.0 takes over, with what 1.0.0 saved in localStorage', good(r) && r.version === '2.0.0' && r.runs === 2, r);
    check('  from app-files/', (r?.dir ?? '').includes('app-files'), r?.dir);
    check("  and doesn't take the update for a crash", r?.errors?.length === 0, r?.errors);
    // The older one's cookies were with every other app's, and stay there
    check('  with cookies of its own', r?.web[0] === (from === 'old' ? 'hi nobody' : 'hi who=appfiles') && await ours(dataOf(home)), r?.web);
    check('  every file has its own name', !(await exists(where + '/app-files/.names.json')) && (await list(where + '/app-files/frontend/pics & more')).length === 1, await list(where + '/app-files/frontend/pics & more'));
    check('  a file 2.0.0 doesn\'t have is gone', !(await exists(where + '/app-files/src/dropped.js')), await list(where + '/app-files/src'));
    if (from === 'old') {
      // It holds the only copy of what 1.0.0 saved, and isn't ours to judge
      await sleep(10000);
      check('  the old copy stays, for the data in it', (await list(home + '/.tjs/tpk_cache')).length === 1, await list(home + '/.tjs/tpk_cache'));
    } else check('  nothing unpacked', !(await exists(home + '/.tjs/tpk_cache')), await list(home + '/.tjs/tpk_cache'));
    await run.quit(); await run.ended; await sleep(1500);
  }
  server.close?.();
}

await sleep(500);
await tjs.remove(dir, { recursive: true, maxRetries: 5 }).catch((e) => console.log('left behind:', dir, String(e)));
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
