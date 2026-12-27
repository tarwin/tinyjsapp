#!/usr/bin/env python3
"""Linux: a built app whose tiny.fetch falls back to curl.

    python3 test/fetch/linux.py [checkout] [--no-setpriv]   (opens a small window a few times)

Builds an app in a temp folder and starts it from the systemd user manager, as the
app menu does. A local server drops the runtime's own attempt, so curl answers.
Checks the answer and headers, that app.quit(), closing the window and a killed
backend while curl waits leave no temp files and no curl, and that no secret is on
a command line. --no-setpriv hides setpriv from the app, so only the backend's own
exit can end curl. Another checkout can be given to compare: 0.84.0 leaves its headers in /tmp.
"""
import json, os, shutil, signal, socket, subprocess, sys, tempfile, threading, time
from pathlib import Path

NOPRIV = '--no-setpriv' in sys.argv
where = [a for a in sys.argv[1:] if not a.startswith('--')]
ROOT = Path(where[0] if where else Path(__file__).parents[2]).resolve()
ID = 'app.tinyjs.test.curl' + str(os.getpid())
H, env = Path.home(), os.environ.get
SHARE = Path(env('XDG_DATA_HOME') or H / '.local/share')
USUAL = [SHARE / ID, Path(env('XDG_STATE_HOME') or H / '.local/state') / ID,
         Path(env('XDG_CACHE_HOME') or H / '.cache') / ID]
SECRET = 'Bearer secret-' + str(os.getpid())
MAIN = '''
const conf = JSON.parse(new TextDecoder().decode(await tjs.readFile(CONF)));
let app0;
export const api = {
  conf: () => conf,
  async done(v) {
    await tjs.writeFile(conf.out, new TextEncoder().encode(JSON.stringify({ ...v, tmp: tjs.tmpDir })));
    setTimeout(() => app0.quit(), 300); return true;
  },
  quitSoon() { setTimeout(() => app0.quit(), 2000); return true; },
};
export function init(app) { app0 = app; }
'''
PAGE = r'''<!doctype html><title>t</title>curl test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
const c = await tiny.api.call('conf');
const headers = { authorization: c.secret, 'x-q': 'a"b\\c' };
if (c.mode === 'answer') {
  const out = {};
  try { const r = await tiny.fetch(c.url + '/ok', { headers }); out.status = r.status; out.text = await r.text(); }
  catch (e) { out.error = String(e); }
  await tiny.api.call('done', out);
} else {
  tiny.fetch(c.url + '/hold', { headers }).catch(() => {});
  if (c.mode === 'quit') tiny.api.call('quitSoon');
  if (c.mode === 'close') setTimeout(() => tiny.win.close(), 2000);
}
</script>'''

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail, flush=True)

# closes on the runtime's attempt (it sends pragma:), answers curl's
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
    body = b'hello from the server'
    c.sendall(b'HTTP/1.1 200 OK\r\ncontent-length: %d\r\nconnection: close\r\n\r\n' % len(body) + body); c.close()
srv = socket.create_server(('127.0.0.1', 0))
def accept():
    while True:
        c, _ = srv.accept()
        threading.Thread(target=client, args=(c,), daemon=True).start()
threading.Thread(target=accept, daemon=True).start()

def until(fn, secs=30):
    end = time.time() + secs
    while time.time() < end:
        if v := fn(): return v
        time.sleep(0.05)
    return fn()

def every():
    for d in Path('/proc').iterdir():
        if d.name.isdigit():
            try: yield (int(d.name), os.readlink(d / 'exe'),
                        (d / 'cmdline').read_bytes().replace(b'\0', b' ').decode('utf-8', 'replace'),
                        int((d / 'stat').read_text().rsplit(')', 1)[1].split()[1]))
            except OSError: pass
def ours(): return {p: exe for p, exe, _, _ in every() if exe.startswith(str(tmp) + '/')}
def children(pids): return {p: cl for p, exe, cl, pp in every() if pp in pids and exe.endswith('/curl')}
def alive(pids): return [p for p, exe, _, _ in every() if p in pids and exe.endswith('/curl')]
def temps(): return set(Path('/tmp').glob('tinyjs-fetch-*'))
def by_curl(path): return [h for p, who, h in seen if p == path and who == 'curl']

n = 0
def start(mode):
    global n
    n += 1; seen.clear(); out.unlink(missing_ok=True)
    conf.write_text(json.dumps({'mode': mode, 'url': f'http://127.0.0.1:{srv.getsockname()[1]}', 'secret': SECRET, 'out': str(out)}))
    # a setpriv that fails its probe, first on PATH
    path = ['--setenv', f"PATH={tmp / 'bin'}:{os.environ['PATH']}"] if NOPRIV else []
    subprocess.run(['systemd-run', '--user', '--quiet', '--collect', '-p', 'KillMode=process', *path,
                    '--unit', f'tinyjs-curltest-{os.getpid()}-{n}', str(app)], check=True)
def gone(): return until(lambda: not ours(), 20)

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-curlapp-')).resolve()
curls = set()
try:
    proj, conf, out = tmp / 'p', tmp / 'conf.json', tmp / 'out.json'
    (proj / 'src/frontend').mkdir(parents=True); (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN.replace('CONF', json.dumps(str(conf)), 1))
    (proj / 'src/frontend/index.html').write_text(PAGE)
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'curltest', 'title': 'Curl Test', 'id': ID, 'version': '1.0.0', 'size': '300x200'}))
    r = subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, capture_output=True, text=True)
    if r.returncode: sys.exit('build failed:\n' + r.stdout + r.stderr)
    app = proj / 'dist/curltest'
    before = temps()
    (tmp / 'bin').mkdir(); (tmp / 'bin/setpriv').write_text('#!/bin/sh\nexit 1\n'); (tmp / 'bin/setpriv').chmod(0o755)

    start('answer'); until(out.exists); time.sleep(0.2)
    res = json.loads(out.read_text()) if out.exists() else {}
    check('answer: app quit by itself', gone(), ours())
    check('answer: 200 and the body reach the page', res.get('status') == 200 and res.get('text') == 'hello from the server', res)
    check('answer: the runtime tried first, curl answered', [x[1] for x in seen] == ['native', 'curl'], [x[:2] for x in seen])
    h = (by_curl('/ok') or [''])[-1]
    check('answer: Authorization and quoted header intact', f': {SECRET}\r\n' in h and 'x-q: a"b\\c\r\n' in h, h)
    check('answer: app uses the temp folder watched here', res.get('tmp') == '/tmp', res)

    for mode in ('quit', 'close', 'kill'):
        start(mode)
        check(f'{mode}: curl is waiting on the server', bool(until(lambda: by_curl('/hold'))), [x[:2] for x in seen])
        cs = children(ours()); curls |= set(cs)
        check(f'{mode}: one curl, run by the app', len(cs) == 1, cs)
        check(f'{mode}: no secret or URL on a command line', cs and not any(SECRET in c or '/hold' in c for c in cs.values()), cs)
        if mode == 'kill':              # nothing can tidy its socket folder then; done here
            socks = [Path(l.split()[-1]).parent for l in Path('/proc/net/unix').read_text().splitlines()
                     if l.endswith('/app.sock') and any(l.split()[-1] in c for p, _, c, _ in every() if p in ours())]
            for p, exe in ours().items():
                if not exe.endswith('/launcher'): os.kill(p, signal.SIGKILL)
        check(f'{mode}: app gone', gone(), ours())
        if mode == 'kill':
            for d in set(socks): shutil.rmtree(d, ignore_errors=True)
        left = temps() - before
        check(f'{mode}: nothing left in /tmp', not left, [(p.name, [f.name for f in p.iterdir()]) for p in left])
        stays = NOPRIV and mode == 'kill'   # nothing of ours runs, and nothing else can tell curl
        check(f'{mode}: curl ' + ('stays, as documented' if stays else 'went with the app'),
              until(lambda: not alive(cs), 2) != stays, alive(cs))
        while held: held.pop().close()
        for p in left: shutil.rmtree(p, ignore_errors=True)
finally:
    for p in [*ours(), *alive(curls)]:
        try: os.kill(p, signal.SIGKILL)
        except ProcessLookupError: pass
    time.sleep(0.5)
    for d in (tmp, *USUAL): shutil.rmtree(d, ignore_errors=True)
    (SHARE / 'applications' / (ID + '.desktop')).unlink(missing_ok=True)
print(f'{fails} FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
