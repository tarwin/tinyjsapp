// A built app must not contain runtime/testing.js, which can read every page
// and call the backend. Builds test/control/app both ways with the real CLI and
// looks for it. tjs stands in for the launcher, so nothing is compiled or shown.
//   bin/tjs run test/control/built.js
// ci: any
const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform);
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const exists = (p) => tjs.stat(p).then(() => true, () => false);

async function copy(from, to, only = () => true) {
  await tjs.makeDir(to, { recursive: true });
  for await (const e of await tjs.readDir(from)) {
    if (e.name === '.build' || e.name === 'dist' || !only(e.name)) continue;
    if (e.isDirectory) await copy(from + '/' + e.name, to + '/' + e.name);
    else await tjs.writeFile(to + '/' + e.name, await tjs.readFile(from + '/' + e.name));
  }
}
async function* files(dir) {
  for await (const e of await tjs.readDir(dir)) {
    if (e.isDirectory) yield* files(dir + '/' + e.name);
    else if (e.isFile) yield dir + '/' + e.name;
  }
}
// Byte search: a built exe is mostly not text
function has(bytes, text) {
  const want = enc.encode(text);
  for (let i = bytes.indexOf(want[0]); i >= 0; i = bytes.indexOf(want[0], i + 1)) {
    let k = 1;
    while (k < want.length && bytes[i + k] === want[k]) k++;
    if (k === want.length) return true;
  }
  return false;
}

await tjs.makeDir(root + '.tmp', { recursive: true });
const dir = (await tjs.makeTempDir(root + '.tmp/built-XXXXXX')).replace(/\\/g, '/');
const tool = dir + '/tool/', app = dir + '/app';
await copy(root + 'runtime', tool + 'runtime');
await tjs.writeFile(tool + 'cli.js', await tjs.readFile(root + 'cli.js'));
const launcher = tool + 'native/' + (IS_WIN ? 'launcher-win.exe' : IS_LINUX ? 'launcher-linux' : 'launcher-macos');
await tjs.makeDir(tool + 'native');
await tjs.writeFile(launcher, await tjs.readFile(tjs.exePath));
if (!IS_WIN) await tjs.chmod(launcher, 0o755);
await copy(root + 'test/control/app', app, (n) => n !== 'test');
await tjs.makeDir(app + '/test');
await tjs.writeFile(app + '/test/none.test.js', enc.encode(`test.skip('nothing', () => {});\n`));

async function cli(...args) {
  const p = tjs.spawn([tjs.exePath, 'run', native(tool + 'cli.js'), ...args], { cwd: native(app), stdin: 'ignore', stdout: 'pipe', stderr: 'pipe',
    env: { ...tjs.env, TINYJS_CONTROL_FILE: app + '/leak.json', TINYJS_TEST: '1' } });
  const read = async (s) => { let t = ''; for (const r = s.getReader(); ;) { const { value, done } = await r.read(); if (done) return t; t += dec.decode(value, { stream: true }); } };
  const [out, err, st] = await Promise.all([read(p.stdout), read(p.stderr), p.wait()]);
  return { code: st.exit_status, text: out + err };
}
// What only testing.js and the lines that start it have
const MARKS = ['__control.reply', 'TINYJS_CONTROL_FILE', 'TINYJS_TEST_DATA', 'createControl', 'tinyjs.control'];
async function marksIn(where) {
  const found = [];
  let n = 0;
  for await (const f of files(where)) {
    n++;
    const bytes = await tjs.readFile(f);
    for (const m of MARKS) if (has(bytes, m)) found.push(f.slice(where.length + 1) + ': ' + m);
  }
  return { n, found };
}

let r = await cli('test');
let m = await marksIn(app + '/.build/app');
check('a dev build has it, so this looks for the right things', MARKS.every((x) => m.found.some((f) => f.endsWith(x))), [m, r]);

r = await cli('build');
check('tinyjs build ran', await exists(app + '/dist'), r);
m = await marksIn(app + '/.build/app');
check('what goes in the app has none of it', m.n > 4 && !m.found.length && !(await exists(app + '/.build/app/testing.js')), m);
// Linux and Windows compress .build/app into the exe, so a search there would
// find nothing whatever it held. A .app has the files themselves.
if (!IS_WIN && !IS_LINUX) {
  m = await marksIn(app + '/dist');
  let ours = 0;
  for await (const f of files(app + '/dist')) if (has(await tjs.readFile(f), 'hello from init')) ours++;
  check('nor has the .app, where the app\'s own code can be found', ours > 0 && !m.found.length, [ours, m, r]);
}
const entry = dec.decode(await tjs.readFile(app + '/.build/app/entry.js'));
check('the generated entry passes no control', !/control\.(start|stop|js)|^\s*control,|testing\.js/m.test(entry), entry);
check('no control file was written', !(await exists(app + '/leak.json')));

await tjs.remove(dir, { recursive: true }).catch((e) => console.log('left behind:', dir, String(e)));
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
