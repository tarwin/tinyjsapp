#!/usr/bin/env python3
"""macOS: a built app whose tiny.fetch falls back to curl.

    python3 test/fetch/mac.py [checkout]   (opens a small window a few times)

Builds an app in a temp folder and starts the .app with `open`, as Finder does. A
local server drops the runtime's own attempt, so curl answers. Checks the answer and
headers, that app.quit() and closing the window while curl waits leave no temp files
and no curl, and that no secret is on a command line. A killed backend leaves no files
either, but its curl stays: macOS can't tie a child to its parent. Another checkout
can be given to compare: 0.84.0 leaves its headers and curl behind.
"""
import json, os, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time
from pathlib import Path

ROOT = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).parents[2]).resolve()
ID = 'app.tinyjs.test.curl' + str(os.getpid())
TITLE = 'Curl Test ' + str(os.getpid())
LIB = Path.home() / 'Library'
USUAL = [LIB / d / ID for d in ('Application Support', 'WebKit', 'Caches', 'HTTPStorages', 'Logs')]
TEMP = Path(subprocess.check_output(['getconf', 'DARWIN_USER_TEMP_DIR'], text=True).strip()).resolve()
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
    """pid -> (parent, executable, command line)"""
    ps = lambda col: dict(l.strip().split(None, 1) for l in subprocess.check_output(
        ['ps', '-axww', '-o', f'pid=,{col}='], text=True, errors='replace').splitlines() if len(l.split(None, 1)) == 2)
    pp, exe, args = ps('ppid'), ps('comm'), ps('args')
    return {int(p): (int(pp[p]), exe[p], args.get(p, '')) for p in pp if p in exe}
def ours(): return {p: e for p, (_, e, _) in every().items() if e.removeprefix('/private').startswith(str(tmp).removeprefix('/private') + '/')}
def is_curl(e): return e.rsplit('/', 1)[-1] == 'curl'
def children(pids): return {p: (pp, a) for p, (pp, e, a) in every().items() if pp in pids and is_curl(e)}
def alive(pids): return [p for p, (_, e, _) in every().items() if p in pids and is_curl(e)]
def temps(): return set(TEMP.glob('tinyjs-fetch-*'))
def by_curl(path): return [h for p, who, h in seen if p == path and who == 'curl']

def start(mode):
    seen.clear(); out.unlink(missing_ok=True)
    conf.write_text(json.dumps({'mode': mode, 'url': f'http://127.0.0.1:{srv.getsockname()[1]}', 'secret': SECRET, 'out': str(out)}))
    subprocess.run(['open', '-n', str(app)], check=True)
def gone(): return until(lambda: not ours(), 20)

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-curlapp-')).resolve()
curls = set()
try:
    proj, conf, out = tmp / 'p', tmp / 'conf.json', tmp / 'out.json'
    (proj / 'src/frontend').mkdir(parents=True); (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN.replace('CONF', json.dumps(str(conf)), 1))
    (proj / 'src/frontend/index.html').write_text(PAGE)
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'curltest', 'title': TITLE, 'id': ID, 'version': '1.0.0', 'size': '300x200'}))
    r = subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, capture_output=True, text=True)
    if r.returncode: sys.exit('build failed:\n' + r.stdout + r.stderr)
    app = proj / 'dist' / (TITLE + '.app')
    before = temps()

    start('answer'); until(out.exists); time.sleep(0.2)
    res = json.loads(out.read_text()) if out.exists() else {}
    check('answer: app quit by itself', gone(), ours())
    check('answer: 200 and the body reach the page', res.get('status') == 200 and res.get('text') == 'hello from the server', res)
    check('answer: the runtime tried first, curl answered', [x[1] for x in seen] == ['native', 'curl'], [x[:2] for x in seen])
    h = (by_curl('/ok') or [''])[-1]
    check('answer: Authorization and quoted header intact', f': {SECRET}\r\n' in h and 'x-q: a"b\\c\r\n' in h, h)
    check('answer: app uses the temp folder watched here', Path(res.get('tmp') or '/').resolve() == TEMP, res)

    for mode in ('quit', 'close', 'kill'):
        start(mode)
        check(f'{mode}: curl is waiting on the server', bool(until(lambda: by_curl('/hold'))), [x[:2] for x in seen])
        cs = children(ours()); curls |= set(cs)
        check(f'{mode}: one curl, run by the app', len(cs) == 1, cs)
        check(f'{mode}: no secret or URL on a command line', cs and not any(SECRET in a or '/hold' in a for _, a in cs.values()), cs)
        if mode == 'kill':              # nothing can tidy its socket folder then; done here
            # -a: both conditions; only the backend and launcher hold it
            held_by = subprocess.run(['lsof', '-a', '-U', '-Fn', '-p', ','.join(map(str, ours()))], capture_output=True, text=True).stdout
            socks = {Path(m).parent for m in re.findall(r'^n(?:->)?(/.*/app\.sock)$', held_by, re.M)}
            check('kill: found its socket folder', len(socks) == 1, socks)
            for pp, _ in cs.values(): os.kill(pp, signal.SIGKILL)
        check(f'{mode}: app gone', gone(), ours())
        if mode == 'kill':
            for d in socks: shutil.rmtree(d, ignore_errors=True)
        left = temps() - before
        check(f'{mode}: nothing left in the temp folder', not left, [(p.name, [f.name for f in p.iterdir()]) for p in left])
        stays = mode == 'kill'   # nothing of ours runs, and nothing else can tell curl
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
print(f'{fails} FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
