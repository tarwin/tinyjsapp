#!/usr/bin/env python3
"""Linux: a built app with "logFile", started the way the app menu does it.

    python3 test/log-file/linux.py      (opens a small window several times)

Builds an app in a temp folder and starts it from the systemd user manager, so
it has the session's environment, no terminal and the journal for stdio: the
first time directly (that writes its .desktop entry), then through the entry.
What the page, the backend, a child and the launcher print, crashes at load, in
a timer and in a rejection, a second launch over the 5 MB cap while the first
runs, a portable folder, a named file, and the option off.
"""
import json, os, re, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ID = 'app.tinyjs.test.log' + str(os.getpid())
TITLE = 'Log Test ' + str(os.getpid())
H, env = Path.home(), os.environ.get
SHARE = Path(env('XDG_DATA_HOME') or H / '.local/share')
LOGS = Path(env('XDG_STATE_HOME') or H / '.local/state') / ID
USUAL = [LOGS, SHARE / ID, Path(env('XDG_CACHE_HOME') or H / '.cache') / ID]
DESKTOP = SHARE / 'applications' / (ID + '.desktop')
CAP = 5 * 1024 * 1024
# The .desktop launch passes no environment on, so the case comes from a file.
MAIN = '''
const mode = new TextDecoder().decode(await tjs.readFile(MODEFILE)).trim();
console.log('module loads, mode ' + mode);
if (mode === 'load') throw new Error('load boom');
let app0;
export const api = { mode: () => mode, done() { setTimeout(() => app0.quit(), 200); return true; } };
export const onQuit = () => console.log('onQuit ran');
export async function init(app) {
  app0 = app;
  console.log('logs in ' + (await app.paths()).logs);
  await tjs.spawn(['/bin/echo', 'from a child']).wait();
  if (mode === 'timer') setTimeout(() => { throw new Error('timer boom'); }, 2500);
  if (mode === 'reject') setTimeout(() => { Promise.reject(new Error('reject boom')); }, 2500);
}
'''
PAGE = '''<!doctype html><meta charset="utf-8"><title>t</title>log test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
const mode = await tiny.api.call('mode');
await tiny.log('from the page é');
// the launcher prints on its stderr that it refuses this (nothing is fetched)
const f = document.createElement('iframe');
f.src = 'tiny-media://proxy/?u=http%3A%2F%2F127.0.0.1%3A9%2F';
document.body.append(f);
if (mode === 'stay') { let n = 0; setInterval(() => tiny.log('tick ' + n++), 200); }
if (mode === 'plain') setTimeout(() => tiny.api.call('done'), 500);
</script>'''

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail, flush=True)

def procs():
    """{pid: exe} of the backend and launcher running from this test's own folder"""
    out = {}
    for d in Path('/proc').iterdir():
        if d.name.isdigit():
            try: exe = os.readlink(d / 'exe')
            except OSError: continue
            if exe.startswith(str(tmp) + '/'): out[int(d.name)] = exe
    return out

def stdio(pid):
    return [os.readlink(f'/proc/{pid}/fd/{n}') for n in (1, 2)]

def webkit_of(pids):
    """WebKit's helper processes started by these (through bwrap or not)"""
    out, kin = {}, set(pids)
    for _ in range(4):
        for d in Path('/proc').iterdir():
            if not d.name.isdigit(): continue
            try: stat, comm = (d / 'stat').read_text(), (d / 'comm').read_text().strip()
            except OSError: continue
            if int(stat.rsplit(')', 1)[1].split()[1]) in kin:
                kin.add(int(d.name))
                if comm.startswith('WebKit'): out[int(d.name)] = comm
    return out

def until(fn, secs=30):
    end = time.time() + secs
    while time.time() < end:
        v = fn()
        if v: return v
        time.sleep(0.1)
    return fn()

def read(p):
    try: return p.read_text(encoding='utf-8')
    except FileNotFoundError: return ''

units = 0
def start(m, direct=False):
    """From the user manager, as GNOME Shell does -> the unit, whose journal has any stray output"""
    global units
    mode.write_text(m)
    units += 1
    unit = f'tinyjs-logtest-{os.getpid()}-{units}'
    cmd = [str(app)] if direct else ['gio', 'launch', str(DESKTOP)]
    subprocess.run(['systemd-run', '--user', '--quiet', '--collect', '--unit', unit,
                    '-p', 'KillMode=process', *cmd], check=True)
    return unit

def journal(unit):
    subprocess.run(['journalctl', '--user', '--sync'], capture_output=True)
    return subprocess.run(['journalctl', '--user', '-o', 'cat', f'_SYSTEMD_USER_UNIT={unit}.service'],
                          capture_output=True, text=True).stdout

def gone(): return until(lambda: not procs(), 20)

def run(m, log, direct=False):
    """Start it, wait for it to come up and go away again -> the log"""
    global unit
    log.unlink(missing_ok=True)
    unit = start(m, direct)
    up = until(lambda: read(log) or procs(), 20)
    check(f'{m}: started, and nothing left running', bool(up) and gone(), procs())
    return read(log)

def build(**cfg):
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'logtest', 'title': TITLE, 'id': ID,
                                                  'version': '1.0.0', 'size': '300x200', **cfg}))
    r = subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, capture_output=True, text=True)
    if r.returncode: sys.exit('build failed:\n' + r.stdout + r.stderr)
    return proj / 'dist/logtest'

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-log-')).resolve()
try:
    proj, mode = tmp / 'p', tmp / 'mode.txt'
    (proj / 'src/frontend').mkdir(parents=True)
    (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN.replace('MODEFILE', json.dumps(str(mode))))
    (proj / 'src/frontend/index.html').write_text(PAGE)
    app = build(logFile=True, portable=True)
    log, old = LOGS / 'app.log', LOGS / 'app.1.log'

    for direct in (True, False):
        how = 'direct' if direct else 'app menu'
        text = run('plain', log, direct)
        check(f'{how}: starts with the header', bool(re.match(rf'--- \S+ {TITLE} 1\.0\.0 \(tinyjs .*, pid \d+\) ---\n', text)), text)
        for want in ['module loads', f'logs in {LOGS}', 'from a child', '[web] from the page é',
                     'tinyjs: tiny-media proxy refused', 'onQuit ran']:
            check(f'{how}: {want!r} once', text.count(want) == 1, text)
        check(f'{how}: private', log.stat().st_mode & 0o777 == 0o600)
        stray = journal(unit)
        check(f'{how}: nothing in the journal', not re.search('module loads|from the page|from a child|proxy refused', stray), stray)
        check(f'{how}: .desktop entry there', DESKTOP.exists())

    text = run('load', log)
    check('load crash: once, with its stack', text.count('load boom') == 1 and '\n    at ' in text, text)
    for m in ('timer', 'reject'):
        text = run(m, log)
        check(f'{m} crash: once, with its stack', text.count(m + ' boom') == 1 and '\n    at ' in text, text)
        check(f'{m} crash: page had logged first', 'from the page' in text, text)

    # a second launch while it runs, with the file over the cap; once through
    # the entry (which only pokes the first copy) and once the binary itself
    log.unlink(missing_ok=True); start('stay')
    check('stay: running', until(lambda: 'tick 3' in read(log)), read(log))
    first = procs()
    check('stay: backend and launcher print to the log',
          len(first) == 2 and all(stdio(p) == [str(log)] * 2 for p in first), {p: (e, stdio(p)) for p, e in first.items()})
    kit = webkit_of(first)
    check("stay: WebKit's processes too", bool(kit) and all(stdio(p)[1] == str(log) for p in kit),
          {p: (c, stdio(p)) for p, c in kit.items()})
    start('stay'); time.sleep(2)
    check('menu again: same copy, no second start line', procs() == first and read(log).count('--- 20') == 1, read(log)[-600:])
    with open(log, 'ab') as f: f.write(b'x' * CAP + b'\n')
    start('stay', direct=True)
    check('second launch: rotated the file the first has open', until(lambda: old.exists() and log.stat().st_size < CAP))
    check('second launch: handed over and went', until(lambda: len(re.findall('^--- 20', read(log), re.M)) == 1
          and procs() == first), f'{first} {procs()} {read(log)[-600:]}')
    n = [int(x) for x in re.findall(r'tick (\d+)', read(log))]
    check('first copy keeps logging', until(lambda: f'tick {(n or [0])[-1] + 5}\n' in read(log)), read(log)[-600:])
    check('no hole left by the truncate', '\0' not in read(log))
    check('the old copy is private too', old.stat().st_mode & 0o777 == 0o600, oct(old.stat().st_mode))
    for p, exe in first.items():
        if exe.endswith('/launcher'): os.kill(p, signal.SIGTERM)
    check('launcher ended: the app goes too', gone(), procs())

    # over the cap at startup
    old.unlink(missing_ok=True); log.write_bytes(b'x' * (CAP + 1)); start('plain')
    until(old.exists); gone()
    check('over the cap at start: moved to app.1.log', old.exists() and old.stat().st_size > CAP and
          'from the page' in read(log) and len(read(log)) < 100000)

    data = proj / (TITLE + ' Data')             # beside the app's folder
    data.mkdir(); log.unlink()
    text = run('plain', data / 'Logs/app.log', direct=True)
    check('portable: logs there, not in the profile', 'from the page' in text and
          f'logs in {data}/Logs' in text and not log.exists(), text)
    shutil.rmtree(data)

    app = build(logFile='my log.txt')
    text = run('plain', LOGS / 'my log.txt')
    check('a named file', 'from the page' in text and not log.exists(), text)

    app = build()
    (LOGS / 'my log.txt').unlink()
    unit = start('plain', direct=True)
    check('off: runs', bool(until(procs, 20)) and gone(), procs())
    check('off: output goes where it did', 'from the page' in journal(unit), journal(unit))
    check('off: no file', not [p for p in LOGS.glob('*') if p != old], list(LOGS.glob('*')))
finally:
    for p in procs(): os.kill(p, signal.SIGKILL)
    time.sleep(1)
    for d in (tmp, *USUAL): shutil.rmtree(d, ignore_errors=True)
    DESKTOP.unlink(missing_ok=True)
print(f'{fails} FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
