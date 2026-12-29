// Did the app close properly last time (runtime/last-run.js), for real: builds
// ./app, ends it in every way there is, and checks what onError hears at the
// next start. Nothing to click.
//   bin/tjs run test/last-run/run.js [--window]
// Without --window the app has no window (mainWindow: false). On Windows give
// the script's full path. The headless half is check.js.
const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform), IS_MAC = !IS_WIN && !IS_LINUX;
const WINDOW = tjs.args.includes('--window');
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const read = (p) => tjs.readFile(p).then((b) => dec.decode(b), () => '');
async function run(argv, opts = {}) {
  const p = tjs.spawn(argv, { stdin: 'ignore', stdout: 'pipe', stderr: 'inherit', ...opts });
  const [text, st] = await Promise.all([p.stdout.text(), p.wait()]);
  return { text, st };
}

const dir = (await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-last-run-XXXXXX')).replace(/\\/g, '/');
const app = dir + '/app';
await tjs.makeDir(app + '/src/frontend', { recursive: true });
for (const f of ['src/main.js', 'src/append.js', 'src/frontend/index.html']) await tjs.writeFile(`${app}/${f}`, await tjs.readFile(`${root}test/last-run/app/${f}`));
const cfg = JSON.parse(await read(root + 'test/last-run/app/tinyjs.json'));
if (!WINDOW) Object.assign(cfg, { mainWindow: false, activation: 'accessory' });
await tjs.writeFile(app + '/tinyjs.json', enc.encode(JSON.stringify(cfg)));
const built = await run([native(root + 'bin/' + (IS_WIN ? 'tjs.exe' : 'tjs')), 'run', native(root + 'cli.js'), 'build'], { cwd: native(app) });
if (built.st.exit_status) throw new Error('build failed\n' + built.text);

const home = dir + '/home';
await tjs.makeDir(home + '/share', { recursive: true });
if (IS_WIN) for (const d of ['Local', 'Roaming']) await tjs.makeDir(home + '/AppData/' + d, { recursive: true });
const data = (IS_WIN ? home + '/AppData/Roaming/' : IS_LINUX ? home + '/share/' : home + '/Library/Application Support/') + cfg.id;
const left = async () => { const l = []; try { for await (const e of await tjs.readDir(data)) if (e.name.startsWith('.running-')) l.push(e.name); } catch {} return l; };
const exe = IS_WIN ? 'dist/lastrun.exe' : IS_LINUX ? 'dist/lastrun' : `dist/${cfg.title}.app/Contents/MacOS/lastrun`;

// The launcher: what we start on macOS, the backend's child elsewhere
async function launcherOf(p, backend) {
  if (IS_MAC) return p.pid;
  const { text } = IS_WIN
    ? await run(['powershell', '-NoProfile', '-Command', `(Get-CimInstance Win32_Process -Filter "ParentProcessId=${backend} and Name='launcher.exe'").ProcessId`])
    : await run(['pgrep', '-P', String(backend), '-x', 'launcher']);
  return Number(text.trim().split(/\s+/)[0]);
}
const kill = (pid, sig) => (IS_WIN ? run(['taskkill', ...(sig === 'close' ? [] : ['/F']), '/PID', String(pid)]) : tjs.kill(pid, sig));

let n = 0;
/** Starts the app and ends it with `how`; -> what onError heard, and the rest. */
async function once(what, how) {
  const out = `${dir}/out-${++n}`;
  const env = { ...tjs.env, HOME: home, USERPROFILE: native(home), APPDATA: native(home + '/AppData/Roaming'), XDG_DATA_HOME: home + '/share', XDG_STATE_HOME: home + '/state', LR_OUT: native(out), LR_DO: what };
  delete env.TJS_HOME;
  const p = tjs.spawn([native(`${app}/${exe}`)], { env, cwd: native(dir), stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' });
  const said = async () => (await read(out)).split('\n').filter(Boolean).map((l) => JSON.parse(l));
  let started;
  for (let i = 0; i < 300 && !(started = (await said()).find((o) => o.started)); i++) await sleep(100);
  if (!started) throw new Error('the app did not start: ' + await read(out));
  if (how) await how({ backend: started.pid, launcher: await launcherOf(p, started.pid) });
  const st = await Promise.race([p.wait(), sleep(15000).then(() => null)]);
  if (!st) { check(`"${what}" ends the app`, false); p.kill('SIGKILL'); }
  // A process we killed may leave the other one a moment more
  await sleep(1500);
  const all = await said();
  return { st, errors: all.filter((o) => o.error).map((o) => ({ ...o.error, ready: o.ready })), quit: all.some((o) => o.quit), left: await left() };
}
/** One way to end, then a start that ends normally. */
async function ends(name, what, how, want) {
  const a = await once(what, how);
  const b = await once('quit');
  const e = b.errors[0];
  if (!want) return check(`${name}: nothing to report`, a.left.length === 0 && b.errors.length === 0, { a, b });
  check(`${name}: reported at the next start`, b.errors.length === 1 && e.source === 'last-run' && e.fatal === false && e.ready && e.window === null
    && want.test(e.message) && e.lastRun.version === '1.2.3' && Date.now() - e.lastRun.started < 60000 && a.left.length === 1, { a, b });
  check('  with the end of its log', e?.lastRun.log.includes('doing: ' + what) && !e.lastRun.log.includes('doing: quit'), e?.lastRun.log);
}
// Windows ends the launcher along with the backend, so nobody can say why
const BACKEND = IS_WIN ? /^the app didn't close properly last time$/ : /^the app didn't close properly last time: the backend ended unexpectedly$/;
const first = await once('quit');
check('the first start: nothing to report', first.errors.length === 0 && first.left.length === 0 && first.quit, first);
if (IS_WIN) { if (WINDOW) await ends('closing the window', 'wait', (p) => kill(p.launcher, 'close')); }
else {
  for (const sig of ['SIGTERM', 'SIGINT', 'SIGHUP']) await ends(sig + ' to the launcher', 'wait', (p) => kill(p.launcher, sig));
  await ends('SIGTERM to both, as at logout', 'wait', (p) => { kill(p.backend, 'SIGTERM'); kill(p.launcher, 'SIGTERM'); });
  await ends('  a moment apart', 'wait', async (p) => { kill(p.backend, 'SIGTERM'); await sleep(IS_LINUX ? 150 : 0); kill(p.launcher, 'SIGTERM'); });
}
if (IS_MAC) await ends('Quit from the Dock', 'wait', (p) => run(['osascript', '-l', 'JavaScript', '-e',
  `ObjC.import('AppKit'); $.NSRunningApplication.runningApplicationWithProcessIdentifier(${p.launcher}).terminate`]));
{
  const a = await once('throw'), b = await once('quit');
  check('an uncaught error: onError hears it once, right then', a.errors.length === 1 && a.errors[0].fatal && a.errors[0].lastRun === null && b.errors.length === 0, { a, b });
}
await ends('the launcher killed', 'wait', (p) => kill(p.launcher, 'SIGKILL'), IS_MAC ? /: the window process ended unexpectedly$/ : IS_LINUX ? /: the window process was killed by SIGKILL$/ : /: the window process exited with status 1$/);
// Not SIGSEGV: WebKitGTK's own handler swallows the first one that isn't a real fault
if (!IS_WIN) await ends('the launcher crashed', 'wait', (p) => kill(p.launcher, 'SIGABRT'), IS_MAC ? /: the window process ended unexpectedly$/ : /: the window process was killed by SIGABRT$/);
await ends('the backend killed', 'wait', (p) => kill(p.backend, 'SIGKILL'), BACKEND);
await ends('both killed at once', 'wait', async (p) => { const k = [kill(p.backend, 'SIGKILL'), kill(p.launcher, 'SIGKILL')]; await Promise.all(k).catch(() => {}); }, /^the app didn't close properly last time/);
await ends('tjs.exit() from the app', 'exit', null, BACKEND);
await tjs.remove(dir, { recursive: true }).catch(() => {});
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
