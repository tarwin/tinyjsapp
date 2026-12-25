#!/usr/bin/env python3
r"""Windows: a built app with "logFile", started the way a double-click does it.

    python test\log-file\win.py        (opens a small window a few times)

Builds an app in a temp folder and starts it through explorer.exe, so it has no
std handles: what the page, the backend and the launcher print, crashes at load
and in a timer, a second launch, the 5 MB cap while running, closing the window,
a portable folder, a named file, and the option off.
"""
import ctypes, json, os, re, shutil, subprocess, sys, tempfile, time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ID = 'app.tinyjs.test.log' + str(os.getpid())
TITLE = 'Log Test ' + str(os.getpid())
LOCAL, ROAMING = Path(os.environ['LOCALAPPDATA']), Path(os.environ['APPDATA'])
LOGS = LOCAL / ID / 'Logs'
CAP = 5 * 1024 * 1024
# explorer.exe passes no environment on, so the case comes from a file.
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
  if (mode === 'timer') setTimeout(() => { throw new Error('timer boom'); }, 1500);
  if (mode === 'reject') setTimeout(() => { Promise.reject(new Error('reject boom')); }, 1500);
}
'''
PAGE = '''<!doctype html><title>t</title>log test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
const mode = await tiny.api.call('mode');
await tiny.log('from the page é');
// the launcher prints why it refuses this one on its stderr
await tiny.hotkey.register('bad', 'cmd+nosuchkey').catch(() => {});
if (mode === 'stay') { let n = 0; setInterval(() => tiny.log('tick ' + n++), 200); }
if (mode === 'plain') setTimeout(() => tiny.api.call('done'), 500);
</script>'''

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail, flush=True)

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
u32 = ctypes.WinDLL('user32', use_last_error=True)
k32.OpenProcess.restype = wintypes.HANDLE
k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
for f in (k32.QueryFullProcessImageNameW, k32.TerminateProcess, k32.CloseHandle): f.argtypes = None

class Entry(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('pid', wintypes.DWORD),
                ('heap', ctypes.c_void_p), ('module', wintypes.DWORD), ('threads', wintypes.DWORD),
                ('ppid', wintypes.DWORD), ('pri', wintypes.LONG), ('flags', wintypes.DWORD),
                ('exe', wintypes.WCHAR * 260)]

def procs():
    """{pid: image path} of processes running from this test's own folder"""
    snap, e, out = wintypes.HANDLE(k32.CreateToolhelp32Snapshot(2, 0)), Entry(), {}
    e.dwSize = ctypes.sizeof(e)
    more = k32.Process32FirstW(snap, ctypes.byref(e))
    while more:
        h = k32.OpenProcess(0x1000, False, e.pid)
        if h:
            buf, n = ctypes.create_unicode_buffer(1024), wintypes.DWORD(1024)
            if k32.QueryFullProcessImageNameW(wintypes.HANDLE(h), 0, buf, ctypes.byref(n)) and \
               buf.value.lower().startswith(str(tmp).lower()):
                out[e.pid] = buf.value
            k32.CloseHandle(wintypes.HANDLE(h))
        more = k32.Process32NextW(snap, ctypes.byref(e))
    k32.CloseHandle(snap)
    return out

def windows(pids):
    out = []
    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def each(hwnd, _):
        pid = wintypes.DWORD()
        u32.GetWindowThreadProcessId(wintypes.HWND(hwnd), ctypes.byref(pid))
        buf = ctypes.create_unicode_buffer(256)
        u32.GetWindowTextW(wintypes.HWND(hwnd), buf, 256)
        if pid.value in pids and u32.IsWindowVisible(wintypes.HWND(hwnd)) and buf.value: out.append(hwnd)
        return True
    u32.EnumWindows(each, 0)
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

def start(m, exe=None):
    mode.write_text(m)
    subprocess.run(['explorer.exe', str(exe or app)])      # its exit code means nothing

def gone(): return until(lambda: not procs(), 20)

def run(m, log):
    """Start it, wait for it to come up and go away again -> the log"""
    log.unlink(missing_ok=True)
    start(m)
    up = until(lambda: read(log) or procs(), 20)
    check(f'{m}: started, and nothing left running', bool(up) and gone(), procs())
    return read(log)

def build(**cfg):
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'logtest', 'title': TITLE, 'id': ID,
                                                  'version': '1.0.0', 'size': '300x200', **cfg}))
    r = subprocess.run([str(ROOT / 'tinyjs.cmd'), 'build'], cwd=proj, capture_output=True, text=True)
    if r.returncode: sys.exit('build failed:\n' + r.stdout + r.stderr)
    found = [p for p in (proj / 'dist').rglob('*.exe') if p.name.lower() != 'launcher.exe']
    assert len(found) == 1, found
    return found[0]

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-log-')).resolve()
try:
    proj, mode = tmp / 'p', tmp / 'mode.txt'
    (proj / 'src/frontend').mkdir(parents=True)
    (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN.replace('MODEFILE', json.dumps(str(mode))), encoding='utf-8')
    (proj / 'src/frontend/index.html').write_text(PAGE, encoding='utf-8')
    app = build(logFile=True, portable=True)
    print('built', app.relative_to(tmp))
    log, old = LOGS / 'app.log', LOGS / 'app.1.log'

    text = run('plain', log)
    check('plain: starts with the header', text.startswith('--- '), text)
    for want in ['module loads', f'logs in {LOGS}', '[web] from the page é',
                 'tinyjs: hotkey "cmd+nosuchkey" not registered', 'onQuit ran']:
        check(f'plain: {want!r} once', text.count(want) == 1, text)

    text = run('load', log)
    check('load crash: once, with its stack', text.count('load boom') == 1 and '\n    at ' in text, text)
    for m in ('timer', 'reject'):
        text = run(m, log)
        check(f'{m} crash: once, with its stack', text.count(m + ' boom') == 1 and '\n    at ' in text, text)
        check(f'{m} crash: page had logged first', 'from the page' in text, text)

    # a second launch while it runs, with the file over the cap
    log.unlink(missing_ok=True); start('stay')
    check('stay: running', until(lambda: 'tick 3' in read(log)), read(log))
    first = set(procs())
    with open(log, 'ab') as f: f.write(b'x' * CAP + b'\n')
    start('stay')
    check('second launch: rotated the file the first has open', until(lambda: old.exists() and log.stat().st_size < CAP), '')
    check('second launch: handed over and went', until(lambda: len(re.findall('^--- ', read(log), re.M)) == 1
          and set(procs()) == first), f'{first} {procs()} {read(log)[-600:]}')
    check('second launch: one window', len(windows(procs())) == 1, windows(procs()))
    n = [int(x) for x in re.findall(r'tick (\d+)', read(log))]
    check('first copy keeps logging', until(lambda: f'tick {(n or [0])[-1] + 5}\n' in read(log)), read(log)[-600:])
    check('no hole left by the truncate', '\0' not in read(log), '')
    for w in windows(procs()): u32.PostMessageW(wintypes.HWND(w), 0x10, 0, 0)      # WM_CLOSE
    check('window closed: quits, onQuit logged', gone() and read(log).rstrip().endswith('onQuit ran'), f'{procs()} {read(log)[-600:]}')

    # over the cap at startup
    old.unlink(missing_ok=True); log.write_bytes(b'x' * (CAP + 1)); start('plain')
    until(lambda: old.exists()); gone()
    check('over the cap at start: moved to app.1.log', old.exists() and old.stat().st_size > CAP and
          'from the page' in read(log) and len(read(log)) < 100000, '')

    data = app.parent / 'data'
    data.mkdir(); log.unlink()
    text = run('plain', data / 'Logs/app.log')
    check('portable: logs there, not in the profile', 'from the page' in text and not log.exists(), text)
    shutil.rmtree(data)

    app = build(logFile='my log.txt')
    text = run('plain', LOGS / 'my log.txt')
    check('a named file', 'from the page' in text and not log.exists(), text)

    app = build()
    (LOGS / 'my log.txt').unlink()
    start('plain')
    check('off: runs', bool(until(procs, 20)) and gone(), procs())
    check('off: no file', not [p for p in LOGS.glob('*') if p != old], list(LOGS.glob('*')))
finally:
    for pid in procs():
        h = k32.OpenProcess(1, False, pid)
        k32.TerminateProcess(wintypes.HANDLE(h), 1); k32.CloseHandle(wintypes.HANDLE(h))
    time.sleep(1)
    for d in (tmp, LOCAL / ID, ROAMING / ID): shutil.rmtree(d, ignore_errors=True)
print(f'{fails} FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
