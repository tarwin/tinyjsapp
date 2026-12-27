#!/usr/bin/env python3
r"""Windows: a built app whose tiny.fetch falls back to curl.

    python test\fetch\win.py [checkout]     (opens a small window a few times)

Builds an app in a temp folder and starts it through explorer.exe. A local server
drops the runtime's own attempt, so curl.exe answers, run through the app's
launcher.exe --run. Checks the answer and headers, that app.quit() and closing the
window while curl waits leave no temp files and no curl.exe, that no secret is on
a command line, and that no console window shows. The last case runs curl without
the wrapper, to prove a console window would be seen (it needs one to show).
Another checkout can be given to compare: 0.84.0 leaves its headers in %TEMP%.
"""
import ctypes, json, os, shutil, socket, subprocess, sys, tempfile, threading, time
from ctypes import wintypes
from pathlib import Path

ROOT = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).parents[2]).resolve()
ID = 'app.tinyjs.test.curl' + str(os.getpid())
TITLE = 'Curl Test ' + str(os.getpid())
LOCAL, ROAMING, TEMP = Path(os.environ['LOCALAPPDATA']), Path(os.environ['APPDATA']), Path(tempfile.gettempdir()).resolve()
SECRET = 'Bearer secret-' + str(os.getpid())

MAIN = '''
const conf = JSON.parse(new TextDecoder().decode(await tjs.readFile(CONF)));
const save = (v) => tjs.writeFile(conf.out, new TextEncoder().encode(JSON.stringify(v)));
let app0;
export const api = {
  conf: () => conf,
  async done(v) { await save({ ...v, tmp: tjs.tmpDir }); setTimeout(() => app0.quit(), 300); return true; },
  quitSoon() { setTimeout(() => app0.quit(), 3000); return true; },
  // control: a console tool started without the wrapper
  async bare() { await tjs.spawn(['curl.exe', '-s', '-m', '2', conf.url + '/slow'],
    { stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' }).wait(); return true; },
};
export function init(app) { app0 = app; }
'''
PAGE = '''<!doctype html><title>t</title>curl test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
const c = await tiny.api.call('conf');
const headers = { authorization: c.secret, 'x-q': 'a"b\\\\c' };
if (c.mode === 'answer') {
  const out = {};
  try { const r = await tiny.fetch(c.url + '/ok', { headers }); out.status = r.status; out.text = await r.text(); }
  catch (e) { out.error = String(e); }
  await tiny.api.call('done', out);
} else if (c.mode === 'bare') { await tiny.api.call('bare'); await tiny.api.call('done', {}); }
else { tiny.fetch(c.url + '/hold', { headers }).catch(() => {}); if (c.mode === 'quit') tiny.api.call('quitSoon'); }
</script>'''

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail, flush=True)

# ---- server: closes on the runtime's attempt (it sends pragma:), answers curl's
seen, held = [], []
def client(c):
    buf = b''
    while b'\r\n\r\n' not in buf:
        d = c.recv(65536)
        if not d: return c.close()
        buf += d
    head = buf.decode('latin1'); path = head.split(' ')[1]
    native = '\r\npragma:' in head.lower()
    seen.append((path, 'native' if native else 'curl', head))
    if native: return c.close()
    if path == '/hold': return held.append(c)
    if path == '/slow': time.sleep(1.5)
    body = b'hello from the server'
    c.sendall(b'HTTP/1.1 200 OK\r\ncontent-length: %d\r\nconnection: close\r\n\r\n' % len(body) + body); c.close()
srv = socket.create_server(('127.0.0.1', 0))
def accept():
    while True:
        c, _ = srv.accept()
        threading.Thread(target=client, args=(c,), daemon=True).start()
threading.Thread(target=accept, daemon=True).start()

# ---- processes and windows
k32, u32 = ctypes.WinDLL('kernel32'), ctypes.WinDLL('user32')
k32.OpenProcess.restype = k32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
class Entry(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('pid', wintypes.DWORD),
                ('heap', ctypes.c_void_p), ('module', wintypes.DWORD), ('threads', wintypes.DWORD),
                ('ppid', wintypes.DWORD), ('pri', wintypes.LONG), ('flags', wintypes.DWORD), ('exe', wintypes.WCHAR * 260)]
def image(pid):
    h = k32.OpenProcess(0x1000, False, pid)
    if not h: return ''
    buf, n = ctypes.create_unicode_buffer(1024), wintypes.DWORD(1024)
    k32.QueryFullProcessImageNameW(wintypes.HANDLE(h), 0, buf, ctypes.byref(n)); k32.CloseHandle(wintypes.HANDLE(h))
    return buf.value
def snapshot():
    snap, e, out = wintypes.HANDLE(k32.CreateToolhelp32Snapshot(2, 0)), Entry(), {}
    e.dwSize = ctypes.sizeof(e)
    more = k32.Process32FirstW(snap, ctypes.byref(e))
    while more:
        out[e.pid] = (e.exe.lower(), e.ppid); more = k32.Process32NextW(snap, ctypes.byref(e))
    k32.CloseHandle(snap)
    return out
def ours(): return {p: i for p in snapshot() if (i := image(p)).lower().startswith(str(tmp).lower())}
def curls(): return {p: pp for p, (n, pp) in snapshot().items() if n == 'curl.exe' and p not in curl0}
def windows():
    out = {}
    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def each(h, _):
        if u32.IsWindowVisible(wintypes.HWND(h)):
            cls, t, pid = ctypes.create_unicode_buffer(256), ctypes.create_unicode_buffer(256), wintypes.DWORD()
            u32.GetClassNameW(wintypes.HWND(h), cls, 256)
            u32.GetWindowThreadProcessId(wintypes.HWND(h), ctypes.byref(pid))
            if cls.value in ('ConsoleWindowClass', 'CASCADIA_HOSTING_WINDOW_CLASS', 'PseudoConsoleWindow'):
                u32.GetWindowTextW(wintypes.HWND(h), t, 256); out[h] = (cls.value, t.value)
        return True
    u32.EnumWindows(each, 0)
    return out
class Watch:
    """every console window that appears, sampled every few ms"""
    def __enter__(s):
        s.base, s.new, s.on, s.n = set(windows()), {}, True, 0
        s.t = threading.Thread(target=s.loop); s.t.start(); return s
    def loop(s):
        while s.on:
            s.new.update({h: v for h, v in windows().items() if h not in s.base}); s.n += 1; time.sleep(0.003)
    def __exit__(s, *a): s.on = False; s.t.join()
def until(fn, secs=30):
    end = time.time() + secs
    while time.time() < end:
        if v := fn(): return v
        time.sleep(0.05)
    return fn()
def temps(): return {p for p in TEMP.glob('tinyjs-fetch-*')}
def start(mode):
    seen.clear(); out.unlink(missing_ok=True)
    conf.write_text(json.dumps({'mode': mode, 'url': f'http://127.0.0.1:{srv.getsockname()[1]}', 'secret': SECRET, 'out': str(out)}))
    subprocess.run(['explorer.exe', str(app)])
def gone(): return until(lambda: not ours(), 20)
def byCurl(path): return [h for p, who, h in seen if p == path and who == 'curl']

curl0, temp0 = set(), temps()
curl0 = set(curls())
tmp = Path(tempfile.mkdtemp(prefix='tinyjs-curlapp-')).resolve()
try:
    proj, conf, out = tmp / 'p', tmp / 'conf.json', tmp / 'out.json'
    (proj / 'src/frontend').mkdir(parents=True); (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN.replace('CONF', json.dumps(str(conf)), 1), encoding='utf-8')
    (proj / 'src/frontend/index.html').write_text(PAGE, encoding='utf-8')
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'curltest', 'title': TITLE, 'id': ID, 'version': '1.0.0', 'size': '300x200'}))
    r = subprocess.run([str(ROOT / 'tinyjs.cmd'), 'build'], cwd=proj, capture_output=True, text=True)
    if r.returncode: sys.exit('build failed:\n' + r.stdout + r.stderr)
    found = [p for p in (proj / 'dist').rglob('*.exe') if p.name.lower() != 'launcher.exe']
    assert len(found) == 1, found
    app = found[0]; print('built', app.relative_to(tmp))

    with Watch() as w:
        start('answer'); until(out.exists); time.sleep(0.2)
        res = json.loads(out.read_text()) if out.exists() else {}
        check('answer: app quit by itself', gone(), ours())
    check('answer: 200 and the body reach the page', res.get('status') == 200 and res.get('text') == 'hello from the server', res)
    check('answer: the runtime tried first, curl answered', [x[1] for x in seen if x[0] == '/ok'][-1:] == ['curl'] and any(x[1] == 'native' for x in seen), [x[:2] for x in seen])
    h = (byCurl('/ok') or [''])[-1]
    check('answer: Authorization and quoted header intact', f': {SECRET}\r\n' in h and 'x-q: a"b\\c\r\n' in h, h)
    check('answer: app uses the temp folder watched here', Path(res.get('tmp', '.')).resolve() == TEMP, res)
    check(f'answer: no console window ({w.n} samples)', not w.new, w.new)

    for mode in ('quit', 'close'):
        with Watch() as w:
            start(mode)
            check(f'{mode}: curl is waiting on the server', bool(until(lambda: byCurl('/hold'))), [x[:2] for x in seen])
            cs = curls(); parents = [image(pp) for pp in cs.values()]
            check(f'{mode}: curl runs under the app\'s launcher.exe', len(cs) == 1 and parents[0].lower().startswith(str(tmp).lower())
                  and parents[0].lower().endswith('launcher.exe'), (cs, parents))
            cl = subprocess.run(['powershell', '-NoProfile', '-Command', "Get-CimInstance Win32_Process | ? { $_.Name -in 'curl.exe','launcher.exe' } | % CommandLine"],
                                capture_output=True, text=True, creationflags=0x08000000).stdout
            check(f'{mode}: no secret or URL on a command line', 'curl' in cl and SECRET not in cl and '/hold' not in cl, cl)
            if mode == 'close':
                hwnd = u32.FindWindowW(None, TITLE)
                check('close: found the window', bool(hwnd)); u32.PostMessageW(wintypes.HWND(hwnd), 0x10, 0, 0)
            check(f'{mode}: app gone', gone(), ours())
            check(f'{mode}: no curl.exe left', until(lambda: not curls(), 5), curls())
        left = temps() - temp0
        check(f'{mode}: nothing left in %TEMP%', not left, [(p.name, [f.name for f in p.iterdir()]) for p in left])
        check(f'{mode}: no console window ({w.n} samples)', not w.new, w.new)
        for p in left: shutil.rmtree(p, ignore_errors=True)

    with Watch() as w:
        start('bare'); until(out.exists); gone()
    check('control: an unwrapped curl.exe does show a console window', bool(w.new), f'{w.n} samples saw none')
finally:
    for pid in ours():
        h = k32.OpenProcess(1, False, pid); k32.TerminateProcess(wintypes.HANDLE(h), 1); k32.CloseHandle(wintypes.HANDLE(h))
    time.sleep(1)
    for d in (tmp, LOCAL / ID, ROAMING / ID): shutil.rmtree(d, ignore_errors=True)
print(f'{fails} FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
