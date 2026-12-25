// "logFile" (#134): what reaches the file, per way of dying, and rotation.
//   bin/tjs run test/log-file/check.js
// `auto` is what this OS really does (redirect on Linux/macOS, hooks on
// Windows); `hook` runs the Windows code path everywhere. The .app, whose
// launcher opens the log, is mac.py's.
// ci: any
import { oldLogPath, rotate } from '../../runtime/log.js';
const WIN = tjs.env.OS === 'Windows_NT';
const here = (await tjs.realPath(tjs.args.at(-1))).replace(/[\\/][^\\/]*$/, '');
const root = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-log-XXXXXX');
const dec = new TextDecoder();
// all backslashes on Windows: tjs resolves a script's imports wrongly from a mixed path
const fixture = here + (WIN ? '\\fixture\\run.js' : '/fixture/run.js');
const read = async (p) => dec.decode(await tjs.readFile(p));
const count = (s, w) => s.split(w).length - 1;
let fail = 0;
const check = (name, ok, detail = '') => { if (!ok) fail++; console.log(ok ? 'ok  ' : 'FAIL', name, ok ? '' : detail); };

async function run(mode, what) {
  const dir = `${root}/${mode}-${what}/new/dir`;
  const p = tjs.spawn([tjs.exePath, 'run', fixture, dir, mode, what],
                      { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe' });
  const [out, err, st] = await Promise.all([p.stdout.text(), p.stderr.text(), p.wait()]);
  return { log: await read(dir + '/app.log').catch((e) => 'no log: ' + e + err), out, err, code: st.exit_status, dir };
}

const cases = [];
for (const mode of ['auto', 'hook']) {
  for (const [what, want, code] of [['plain', null, 0], ['timer', 'timer boom', 1],
    ['reject', 'reject boom', 1], ['load', 'load boom', 1],
    ...(mode === 'auto' && !WIN ? [['child', 'from child', 0]] : [])])
    cases.push(run(mode, what).then((r) => ({ ...r, mode, what, want, wantCode: code })));
}
for (const r of await Promise.all(cases)) {
  const n = `${r.mode} ${r.what}: `;
  check(n + 'header', /^--- \d{4}-.* Log Test 1\.2\.3 \(tinyjs dev, pid \d+\) ---\n/.test(r.log), r.log);
  if (r.what !== 'load') check(n + 'console', r.log.includes('out é { a: 1 }\nerr line\n'), r.log);
  if (r.want) check(n + 'error once, with its stack', count(r.log, r.want) === 1 && (!r.wantCode || /\n +at /.test(r.log)), r.log);
  check(n + 'exit code', r.code === r.wantCode, `${r.code}`);
  check(n + 'console not on stdout', !r.out.includes('out é'), r.out);
  if (!WIN) check(n + 'private', ((await tjs.stat(r.dir + '/app.log')).mode & 0o777) === 0o600);
}

check('old name', oldLogPath('/a.b/app.log') === '/a.b/app.1.log' && oldLogPath('/a.b/log') === '/a.b/log.1');
const p = root + '/r.log';
await tjs.writeFile(p, new TextEncoder().encode('first\n'));
check('small: kept', !(await rotate(p, 6)) && (await read(p)) === 'first\n');
check('big: copied and emptied', await rotate(p, 5) && (await read(p)) === '' && (await read(root + '/r.1.log')) === 'first\n');
check('missing: no throw', (await rotate(root + '/nope.log', 1)) === false);

// a folder that can't be made: the app still starts, and says why
await tjs.writeFile(root + '/file', new Uint8Array(0));
const q = tjs.spawn([tjs.exePath, 'run', fixture, root + '/file/x', 'auto', 'plain'],
                    { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe' });
const [qo, qe] = await Promise.all([q.stdout.text(), q.stderr.text()]);
check('unusable folder: runs, unlogged', qo.includes('out é') && qe.includes('"logFile" can\'t use'), qo + qe);

await tjs.remove(root, { recursive: true }).catch(() => {});
console.log(fail ? `${fail} FAILED` : 'all passed');
tjs.exit(fail ? 1 : 0);
