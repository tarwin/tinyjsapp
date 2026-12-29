// runtime/last-run.js on its own: which leftover files count as a run that didn't
// close properly, and which part of the log goes with it.
//   bin/tjs run test/last-run/check.js
// ci: any
// A real app, really killed: test/last-run/run.js.
import { startRun, lastLog } from '../../runtime/last-run.js';

const enc = new TextEncoder(), dec = new TextDecoder();
const IS_WIN = tjs.env.OS === 'Windows_NT', IS_LINUX = !IS_WIN && /linux/i.test(navigator.platform);
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
// check.js runs under tjs itself: no display to lose on Linux, whatever this machine has
for (const k of ['WAYLAND_DISPLAY', 'DISPLAY']) delete tjs.env[k];

await tjs.makeDir(tjs.cwd + '/.tmp', { recursive: true });
const root = await tjs.makeTempDir(tjs.cwd + '/.tmp/lastrun-XXXXXX');
let n = 0;
const fresh = () => `${root}/${++n}`;
const names = async (d) => { const out = []; for await (const e of await tjs.readDir(d)) out.push(e.name); return out.sort(); };
const put = (p, text) => tjs.writeFile(p, enc.encode(text));
const own = `.running-${tjs.pid}.json`;
const GONE = 999999999;   // no such process

{
  const dir = fresh() + '/not/there yet é';
  const run = await startRun({ dir, version: '1.0.0' });
  check('a first start: nothing to report, and a file for this run', run.last === null && (await names(dir)).join() === own, run);
  await run.ended({ exit_status: 0, term_signal: null });
  check('  a normal end removes it', (await names(dir)).length === 0, await names(dir));
  check('  and the next start is quiet', (await startRun({ dir, version: '1.0.0' })).last === null);
}
{
  const dir = fresh();
  await startRun({ dir, version: '1.0.0' });
  const { last } = await startRun({ dir, version: '1.1.0' });
  check('a file left over: reported', last?.version === '1.0.0' && last.pid === tjs.pid && Date.now() - last.started < 5000 && last.reason === '' && last.log === '', last);
  check('  once', (await names(dir)).join() === own, await names(dir));
}
for (const [status, want] of [
  [{ exit_status: 0, term_signal: 'SIGSEGV' }, 'the window process was killed by SIGSEGV'],
  [{ exit_status: 3, term_signal: null }, 'the window process exited with status 3'],
  [null, 'the window process ended unexpectedly'],
]) {
  const dir = fresh();
  await (await startRun({ dir, version: '1' })).ended(status);
  const { last } = await startRun({ dir, version: '1' });
  check(want, last?.reason === want, last);
}
{
  const dir = fresh();
  const run = await startRun({ dir, version: '1' });
  await tjs.remove(run.file);   // the launcher did
  await run.ended({ exit_status: 1, term_signal: null });
  check('gone when the launcher ended: stays gone', (await names(dir)).length === 0, await names(dir));
}
{
  const dir = fresh();
  await tjs.makeDir(dir);
  await put(`${dir}/.running-${GONE}.json`, '{"pid":');
  await put(`${dir}/.running-${GONE - 1}.json`, JSON.stringify({ version: '2', started: Date.now() }));
  await put(`${dir}/.running-x.json`, 'not ours');
  await put(`${dir}/store.json`, '{}');
  const { last } = await startRun({ dir, version: '3' });
  check('two left over, one cut off: the newest that says when', last?.pid === GONE - 1 && last.version === '2', last);
  check('  other files are left alone', (await names(dir)).join() === [own, '.running-x.json', 'store.json'].sort().join(), await names(dir));
}
if (!IS_WIN) {
  const dir = fresh();
  await tjs.makeDir(dir);
  const other = tjs.spawn([tjs.exePath, 'eval', 'setTimeout(() => {}, 60000)'], { stdin: 'ignore', stdout: 'ignore' });
  const sleep = tjs.spawn(['sleep', '60'], { stdin: 'ignore', stdout: 'ignore' });
  await put(`${dir}/.running-${other.pid}.json`, JSON.stringify({ version: '1', started: Date.now() }));
  await put(`${dir}/.running-${sleep.pid}.json`, JSON.stringify({ version: '1', started: Date.now() - 1 }));
  const { last } = await startRun({ dir, version: '1' });
  check("another copy that's running isn't reported, a reused pid is", last?.pid === sleep.pid && (await names(dir)).includes(`.running-${other.pid}.json`), last);
  other.kill(); sleep.kill();
  await Promise.all([other.wait(), sleep.wait()]);
}
for (const [what, was, want] of [
  ['before the computer started, no reason given: not reported', { started: 5 }, null],
  ['  with a reason: reported', { started: 5, reason: 'x' }, 'x'],
  ['another desktop session: not reported', { started: Date.now() - 1000, display: { path: root, id: 'other' } }, null],
  ['  with a reason: reported', { started: Date.now() - 1000, display: { path: root, id: 'other' }, reason: 'x' }, 'x'],
]) {
  const dir = fresh();
  await tjs.makeDir(dir);
  const { reason, ...line } = was;
  await put(`${dir}/.running-${GONE}.json`, JSON.stringify({ version: '1', ...line }) + (reason ? '\n{"reason":"x"}' : ''));
  const { last } = await startRun({ dir, version: '1' });
  check(what, (last?.reason ?? null) === want && (await names(dir)).join() === own, last);
}
if (IS_LINUX) {
  const dir = fresh();
  const run = await startRun({ dir, version: '1' });
  tjs.env.XDG_RUNTIME_DIR = root;
  tjs.env.WAYLAND_DISPLAY = 'wayland-gone';
  await run.ended({ exit_status: 1, term_signal: null });
  delete tjs.env.WAYLAND_DISPLAY;
  check('the desktop went first (logout): not reported', (await names(dir)).length === 0, await names(dir));
}
{
  const file = fresh();
  await put(file, 'in the way');
  check("a folder that can't be used: no report, no throw", await startRun({ dir: file, version: '1' }) === null);
}

const head = (pid, at = '2026-12-28T00:00:00.000Z') => `--- ${at} App 1.0.0 (tinyjs 0.87.0, pid ${pid}) ---\n`;
{
  const dir = fresh(), log = `${dir}/app.log`;
  await tjs.makeDir(dir);
  await put(log, head(1) + 'older\n' + head(77) + 'line one\nsegfault é\n\n' + head(tjs.pid) + 'new run\n');
  check("the log: only that run's lines", await lastLog(log, 77) === 'line one\nsegfault é', await lastLog(log, 77));
  await put(log, (head(77) + 'a\nb\n' + head(tjs.pid)).replace(/\n/g, '\r\n'));
  check('  with Windows line ends', await lastLog(log, 77) === 'a\nb', await lastLog(log, 77));
  await put(log, head(tjs.pid) + 'x\n' + head(tjs.pid) + 'now\n');
  check('  when the pid came round again', await lastLog(log, tjs.pid) === 'x', await lastLog(log, tjs.pid));
  await put(`${dir}/app.1.log`, head(77) + 'before the rotation\n');
  await put(log, head(tjs.pid));
  check('  just rotated: from the older file', await lastLog(log, 77) === 'before the rotation', await lastLog(log, 77));
  const long = Array.from({ length: 40000 }, (_, i) => `line ${i} é`).join('\n');
  await put(log, head(77) + long + '\n' + head(tjs.pid));
  const got = await lastLog(log, 77);
  check('  a long one: the end of it, in whole lines', got.length <= 8000 && got.length > 7900 && got.startsWith('line ') && got.endsWith('line 39999 é') && !got.includes('\ufffd'), [got.length, got.slice(0, 30), got.slice(-30)]);
  check('  no log', await lastLog(null, 77) === '' && await lastLog(`${dir}/none.log`, 77) === '');
}
await tjs.remove(root, { recursive: true }).catch(() => {});
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
