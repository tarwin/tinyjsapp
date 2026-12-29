// ci: any
// Nothing piles up in ~/.tjs (#135): a build unpacks nothing, and what older
// ones left is cleared without touching a running app or anyone else's files.
//   bin/tjs run test/unpacked/check.js
// With real windows, updates and portable apps: test/app-files/run.js.
import { NAMES_FILE, plainNames, realNames } from '../../runtime/zip-names.js';
import { buildIdOf, carryOver, findUnpacked, removeUnpacked, runningBuilds, tidyHome } from '../../runtime/unpacked.js';

const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform);
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
const is = (what, got, want = true) => {
  const ok = JSON.stringify(got) === JSON.stringify(want);
  if (!ok) failed++;
  console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : `\n  got  ${JSON.stringify(got)}\n  want ${JSON.stringify(want)}`}`);
};
const exists = (p) => tjs.lstat(p).then(() => true, () => false);
const list = async (d) => { const out = []; try { for await (const e of await tjs.readDir(d)) out.push(e.name); } catch {} return out.sort(); };
const write = async (p, s) => { await tjs.makeDir(p.replace(/\/[^/]*$/, ''), { recursive: true }); await tjs.writeFile(p, enc.encode(s)); };

const dir = (await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-unpacked-XXXXXX')).replace(/\\/g, '/');
let homes = 0;
const newHome = async () => { const h = `${dir}/home${++homes}`; await tjs.makeDir(h); return h; };
const id = (c) => c.repeat(32);
const entry = (app, title = app) => `import { createApp } from './bridge.js';\nimport * as appMod from "./src/main.js";\n\nconst app = await createApp({\n  title: ${JSON.stringify(title)},\n  version: "1.0.0",\n  id: ${JSON.stringify(app)},\n});\n`;
const put = (home, build, text, under = '') => write(`${home}/.tjs/tpk_cache/${under}${build}/entry.js`, text);
const left = (home) => list(home + '/.tjs/tpk_cache');

// ---- which folders are ours
{
  const home = await newHome();
  await put(home, id('a'), entry('one', 'It\'s "One"\n  id: "two",'));
  await put(home, id('b'), entry('two'));
  await put(home, id('c'), 'console.log("another txiki.js program")');
  await put(home, 'not-a-build', entry('one'));
  const outside = dir + '/outside';
  await write(outside + '/entry.js', entry('one'));
  if (!IS_WIN) await tjs.symlink(outside, `${home}/.tjs/tpk_cache/${id('d')}`);
  const found = await findUnpacked(home);
  is('finds tinyjs apps, not other programs, links or odd names', found.map((c) => [c.build[0], c.id, c.version]).sort(), [['a', 'one', '1.0.0'], ['b', 'two', '1.0.0']]);
  is('a title can\'t pass for an id', found.find((c) => c.build === id('a'))?.title, 'It\'s "One"\n  id: "two",');
  is('not knowing what runs: nothing goes', [(await removeUnpacked({ home, running: null })).unknown, (await left(home)).length], [true, IS_WIN ? 4 : 5]);
  const r = await removeUnpacked({ id: 'one', home, running: new Set() });
  is('one app\'s copies', [r.removed.map((c) => c.id), (await left(home)).includes(id('b')), (await left(home)).includes(id('a'))], [['one'], true, false]);
  await removeUnpacked({ home, running: new Set() });
  is('every tinyjs app\'s, and nothing else', await left(home), IS_WIN ? [id('c'), 'not-a-build'] : [id('c'), id('d'), 'not-a-build']);
  is('what a link points at is still there', await exists(outside + '/entry.js'));
}
// ---- running apps
{
  const home = await newHome();
  await put(home, id('a'), entry('one'));
  await put(home, id('b'), entry('one'));
  await put(home, id('c'), entry('one'), id('b') + '/tpk_cache/');   // updated itself, so it's inside the old one
  await put(home, id('e'), entry('one'));
  const r = await removeUnpacked({ id: 'one', home, running: new Set([id('a'), id('c')]) });
  is('keeps a running app\'s folder, and one that holds a running app\'s', [r.kept.map((c) => c.build[0]).sort(), await left(home)], [['a', 'b'], [id('a'), id('b')]]);
  await write(`${home}/.tjs/tpk_cache/.removing-${id('f')}/x`, 'x');
  await removeUnpacked({ home, running: new Set() });
  is('clears a half-finished removal, then the empty folders', await exists(home + '/.tjs'), false);
}
// ---- what an old app saved in its copy
{
  const home = await newHome(), head = '# Netscape HTTP Cookie File\n', cache = home + '/.tjs/tpk_cache/';
  await put(home, id('a'), entry('one'));                    // saved nothing
  await write(cache + id('a') + '/cookies.txt', head);
  await put(home, id('b'), entry('one'));
  await write(cache + id('b') + '/localStorage.db', 'older');
  await put(home, id('c'), entry('one'));                    // updated itself: the last one is inside
  await put(home, id('d'), entry('one'), id('c') + '/tpk_cache/');
  await write(cache + id('c') + '/tpk_cache/' + id('d') + '/localStorage.db', 'newest');
  await put(home, id('e'), entry('two'));                    // another app's, and newer
  await write(cache + id('e') + '/localStorage.db', 'not ours');
  await put(home, id('f'), entry('one'));
  await write(cache + id('f') + '/cookies.txt', head + 'x.com\tTRUE\t/\tFALSE\t0\ta\tb\n');
  const t = Date.now() / 1000;
  const age = (p, s) => tjs.utime(cache + p + '/localStorage.db', new Date((t - s) * 1000), new Date((t - s) * 1000));
  await age(id('b'), 500); await age(id('c') + '/tpk_cache/' + id('d'), 300); await age(id('e'), 100);
  const data = dir + '/data-one';
  await tjs.makeDir(data);
  await carryOver('one', data, { home });
  is('the last localStorage of this app is carried over', [dec.decode(await tjs.readFile(data + '/localStorage.db').catch(() => new Uint8Array())), await list(data)], ['newest', ['localStorage.db']]);
  await tjs.writeFile(data + '/localStorage.db', enc.encode('mine'));
  await carryOver('one', data, { home });
  is('but never over one it has', dec.decode(await tjs.readFile(data + '/localStorage.db')), 'mine');
  await carryOver('three', data + '/none', { home });
  is('nor for an app that had none', await exists(data + '/none'), false);
  const r = await removeUnpacked({ home, running: new Set() });
  is('a copy with saved data in it stays', [r.removed.map((c) => c.build[0]), await left(home)], [['a'], [id('b'), id('c'), id('e'), id('f')]]);
}
// ---- ~/.tjs itself
{
  const head = '# Netscape HTTP Cookie File\n';
  for (const [what, files, stays] of [
    ['only a cookie file with no cookies', { 'cookies.txt': head }, false],
    ['a cookie', { 'cookies.txt': head + 'x.com\tTRUE\t/\tFALSE\t0\ta\tb\n' }, true],
    ['an HttpOnly cookie', { 'cookies.txt': head + '#HttpOnly_x.com\tTRUE\t/\tFALSE\t0\ta\tb\n' }, true],
    ['another file', { 'cookies.txt': head, 'localStorage.db': 'x' }, true],
    ['another program\'s copy', { ['tpk_cache/' + id('c') + '/main.js']: 'x' }, true],
  ]) {
    const home = await newHome();
    for (const [f, s] of Object.entries(files)) await write(home + '/.tjs/' + f, s);
    await tidyHome(home);
    const now = []; for (const f of Object.keys(files)) now.push(await exists(home + '/.tjs/' + f));
    is(`~/.tjs with ${what} ${stays ? 'is left as it is' : 'goes'}`, [await exists(home + '/.tjs'), now.every(Boolean)], [stays, stays]);
  }
}

// ---- file names in a Windows update zip
{
  const at = dir + '/names', files = ['app-files/entry.js', 'app-files/frontend/日本.html', 'app-files/frontend/фото #1/ü.png', 'app-files/frontend/фото #1/~1', 'resources/имя/a.txt', 'extra ü.txt'];
  for (const f of files) await write(at + '/' + f, f);
  const all = async (d, under = '') => { const out = []; for await (const e of await tjs.readDir(d)) out.push(...(e.isDirectory ? await all(d + '/' + e.name, under + e.name + '/') : [under + e.name])); return out.map((n) => n.normalize('NFC')).sort(); };
  is('names tar.exe may not know are replaced', await plainNames(at, ['app-files', 'resources', 'executables']), 4);
  const packed = (await all(at)).filter((f) => !f.startsWith('extra'));
  is('  all of them, inside folders too', [packed.length, packed.every((f) => /^[\x20-\x7e]+$/.test(f)), packed.includes(NAMES_FILE)], [6, true, true]);
  await write(at + '/app-files/frontend/日本.html', 'from the version before');
  await realNames(at);
  is('  and put back', await all(at), [...files].sort());
  const texts = []; for (const f of files) texts.push(await tjs.readFile(at + '/' + f).then((b) => dec.decode(b), String));
  is('  each with its own content', texts, files);
}

// ---- real exes
const spawn = async (argv, opts = {}) => {
  const p = tjs.spawn(argv, { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe', ...opts });
  const read = async (s) => { let t = ''; for (const r = s.getReader(); ;) { const { value, done } = await r.read(); if (done) return t; t += dec.decode(value, { stream: true }); } };
  const [out, err, st] = await Promise.all([read(p.stdout), read(p.stderr), p.wait()]);
  return { code: st.exit_status, out, err };
};
{
  // As tinyjs 0.85.0 and older built one: it unpacks itself
  const home = await newHome(), exe = dir + '/oldapp' + (IS_WIN ? '.exe' : '');
  await write(dir + '/old/app/app.json', '{"version":0,"build":{},"main":"entry.js"}');
  await write(dir + '/old/app/entry.js', entry('oldapp').replace(/[^]*/, (s) => `/*\n${s}*/ console.log('up'); setTimeout(() => {}, 60000);`));
  await spawn([tjs.exePath, 'app', 'compile', native(exe)], { cwd: native(dir + '/old') });
  const build = await buildIdOf(exe);
  is('reads the build id of an old build', /^[0-9a-f]{32}$/.test(build ?? ''));
  is('and none from a plain exe', await buildIdOf(tjs.exePath), null);
  const p = tjs.spawn([native(exe)], { env: { ...tjs.env, HOME: home, USERPROFILE: native(home) }, stdin: 'ignore', stdout: 'pipe', stderr: 'inherit' });
  await p.stdout.getReader().read();
  is('it unpacked itself, as they do', await left(home), [build]);
  if (IS_WIN) {
    // Listing processes takes the launcher, which CI doesn't build
    const launcher = native(root + 'native/launcher-win.exe');
    is('without the launcher, nobody knows what runs', await runningBuilds(native(dir + '/none.exe')), null);
    if (await exists(launcher)) is('sees it running', (await runningBuilds(launcher))?.has(build));
  } else {
    is('sees it running', (await runningBuilds())?.has(build));
    is('so its folder stays', [(await removeUnpacked({ home })).kept.length, await left(home)], [1, [build]]);
  }
  p.kill('SIGKILL'); await p.wait();
  if (!IS_WIN) {
    is('closed: it goes', [(await removeUnpacked({ home })).removed.length, await exists(home + '/.tjs/tpk_cache')], [1, false]);
  }
}
{
  // What `tinyjs build` makes now. tjs stands in for the launcher, so nothing is
  // compiled or shown: the app stops as its own code loads.
  const tool = dir + '/tool/', app = dir + '/a #1 50% é/app', home = await newHome();
  await tjs.makeDir(tool + 'native', { recursive: true });
  await tjs.makeDir(tool + 'runtime');
  for (const f of await list(root + 'runtime')) await tjs.writeFile(tool + 'runtime/' + f, await tjs.readFile(root + 'runtime/' + f));
  await tjs.writeFile(tool + 'cli.js', await tjs.readFile(root + 'cli.js'));
  const launcher = tool + 'native/' + (IS_WIN ? 'launcher-win.exe' : IS_LINUX ? 'launcher-linux' : 'launcher-macos');
  await tjs.writeFile(launcher, await tjs.readFile(tjs.exePath));
  if (!IS_WIN) await tjs.chmod(launcher, 0o755);
  await write(app + '/tinyjs.json', '{ "name": "newapp", "id": "app.tinyjs.test.unpacked", "version": "1.0.0", "portable": true }');
  await write(app + '/src/frontend/index.html', '<!doctype html><title>x</title>');
  await write(app + '/src/backend/more.js', 'export default "more";');
  await write(app + '/src/backend/main.js', `import more from './more.js';
const before = localStorage.getItem('a');
localStorage.setItem('a', 'b');
console.log(JSON.stringify({ more, before, home: tjs.env.TJS_HOME, args: tjs.args.slice(1), dir: import.meta.dirname }));
tjs.exit(7);`);
  // A copy an older build of the same app left, and another app's
  await put(home, id('a'), entry('app.tinyjs.test.unpacked'));
  await put(home, id('b'), entry('another'));
  const env = { ...tjs.env, HOME: home, USERPROFILE: native(home), APPDATA: native(home + '/roaming'), XDG_DATA_HOME: home + '/share' };
  delete env.TJS_HOME;
  const r = await spawn([tjs.exePath, 'run', native(tool + 'cli.js'), 'build'], { cwd: native(app), env });
  const dist = app + '/dist', exe = dist + '/newapp' + (IS_WIN ? '.exe' : '');
  is('tinyjs build', [await exists(exe), await list(dist + '/app-files')], [true, ['bridge.js', 'entry.js', 'frontend', 'last-run.js', 'log.js', 'oauth.js', 'src', 'unpacked.js', 'update-signing.js', 'update.js', ...(IS_WIN ? ['zip-names.js'] : [])]]);
  if (!(await exists(exe))) console.log(r.out + r.err);
  // On Windows the stand-in can't say what's running, so it's left alone there
  is('it clears this app\'s old copies', await left(home), IS_WIN ? [id('a'), id('b')] : [id('b')]);
  is('the exe has nothing to unpack', await buildIdOf(exe), null);

  const usual = IS_WIN ? home + '/roaming' : IS_LINUX ? home + '/share' : home + '/Library/Application Support';
  const run = async (e = env) => { const o = await spawn([native(exe), 'one', '--two'], { env: e, cwd: native(dir) }); try { return { ...JSON.parse(o.out), code: o.code }; } catch { return o; } };
  const got = await run();
  is('starts from a folder with # and % in its name, arguments and exit code intact', [got.more, got.args, got.code], ['more', ['one', '--two'], 7]);
  is('its files run where they are', (got.dir ?? '').replace(/\\/g, '/').endsWith('/a #1 50% é/app/dist/app-files/src'));
  is('the backend\'s localStorage goes with the app\'s data', [got.home, await exists(usual + '/app.tinyjs.test.unpacked/localStorage.db')], [IS_WIN ? native(home + '/roaming') + '/app.tinyjs.test.unpacked' : usual + '/app.tinyjs.test.unpacked', true]);
  is('nothing was unpacked', await left(home), IS_WIN ? [id('a'), id('b')] : [id('b')]);

  {
    // Updated from an old build, which kept its localStorage in its copy
    const h = await newHome();
    await put(h, id('a'), entry('app.tinyjs.test.unpacked'));
    await tjs.writeFile(`${h}/.tjs/tpk_cache/${id('a')}/localStorage.db`, await tjs.readFile(usual + '/app.tinyjs.test.unpacked/localStorage.db'));
    const o = await run({ ...env, HOME: h, USERPROFILE: native(h), APPDATA: native(h + '/roaming'), XDG_DATA_HOME: h + '/share' });
    is('after an update from an old build, its localStorage is there', [got.before, o.before, await left(h)], [null, 'b', [id('a')]]);
  }
  if (IS_WIN || IS_LINUX) {
    const data = IS_WIN ? dist + '/data' : app + '/newapp Data';
    await tjs.makeDir(data);
    await run();
    // On Windows the launcher checks the folder and makes it private. The
    // stand-in can't, so the app must stay out of it (test/app-files/run.js has
    // the real one).
    if (IS_WIN) is('portable: not in a folder it couldn\'t make private', await list(data), []);
    else is('portable: in the portable folder', await list(data), ['localStorage.db']);
    await tjs.remove(data, { recursive: true });
  }
  {
    // A backend that keeps cookies: Windows starts the exe twice for those
    await write(app + '/src/backend/more.js', `const s = tjs.serve({ port: 0, listenIp: '127.0.0.1', fetch: (q) => new Response(q.headers.get('cookie') ?? 'none', { headers: { 'set-cookie': 'who=me; Path=/; Max-Age=999' } }) });
const get = async () => (await fetch('http://127.0.0.1:' + s.port + '/', { credentials: 'include' })).text();
export default [await get(), await get()];`);
    const b = await spawn([tjs.exePath, 'run', native(tool + 'cli.js'), 'build'], { cwd: native(app), env });
    const o = await run();
    is('cookies: kept, with arguments and exit code still intact', [o.more, o.args, o.code], [['none', 'who=me'], ['one', '--two'], 7]);
    if (!o.more) console.log(b.out + b.err);
    is('  in the app\'s data folder', /\twho\tme/.test(dec.decode(await tjs.readFile(usual + '/app.tinyjs.test.unpacked/cookies.txt').catch(() => new Uint8Array()))));
    const jar = await tjs.readFile(home + '/.tjs/cookies.txt').then((x) => dec.decode(x), () => '');
    is('  and not in the one every app shares', jar.includes('who'), false);
    is('  there the next time', (await run()).more, ['who=me', 'who=me']);
  }
  if (!IS_WIN) {   // a message box there
    await tjs.remove(dist + '/app-files', { recursive: true });
    const o = await spawn([exe], { env });
    is('without app-files/ it says so', [o.code, /app-files is missing/.test(o.err)], [1, true]);
  }
}

if (IS_WIN) await new Promise((r) => setTimeout(r, 1000));   // an exe that just ended can still be in use
await tjs.remove(dir, { recursive: true, maxRetries: 5 }).catch((e) => console.log('left behind:', dir, String(e)));
console.log(failed ? `${failed} failed` : 'all passed');
tjs.exit(failed ? 1 : 0);
