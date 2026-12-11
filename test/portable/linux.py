#!/usr/bin/env python3
"""Linux: a built app with "portable" keeps everything in the folder beside it.

    python3 test/portable/linux.py      (opens a small window several times)

Builds an app in a temp folder, copies dist/ to <tmp>/here/MyApp, and runs it
without its "<title> Data" folder, with it, after moving both elsewhere, with
the folder unwritable, beside an installed copy, and with a named folder. Each
run the page counts up in localStorage, IndexedDB, a cookie and tiny.store.
Also checks that `tinyjs build` rejects bad "portable" values.
"""
import json, os, shutil, signal, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ID = 'app.tinyjs.test.portable' + str(os.getpid())
TITLE = 'Portable Test ' + str(os.getpid())
H = Path.home()
env = os.environ.get
USUAL = [Path(env('XDG_DATA_HOME') or H / '.local/share') / ID,
         Path(env('XDG_CACHE_HOME') or H / '.cache') / ID,
         Path(env('XDG_STATE_HOME') or H / '.local/state') / ID]
DESKTOP = Path(env('XDG_DATA_HOME') or H / '.local/share') / 'applications' / (ID.lower() + '.desktop')

# The result goes beside the app's folder (out-<folder>.json), so two copies
# running at once don't overwrite each other's.
MAIN = '''
let app0;
export const api = {
  async step(page) {
    const n = (await app0.store.get('n')) ?? 0;
    await app0.store.set('n', n + 1);
    const jar = await app0.cookies.get({ name: 'n' });
    await app0.cookies.set({ name: 'n', value: String(Number(jar[0]?.value ?? 0) + 1),
                             domain: 'example.com', path: '/', expires: Date.now() + 864e5 });
    const dir = tjs.exePath.replace(/\\/[^/]*$/, '');
    const out = dir.replace(/\\/[^/]*$/, '') + '/out-' + dir.replace(/^.*\\//, '') + '.json';
    const res = { ...page, store: n, cookie: Number(jar[0]?.value ?? 0), paths: await app0.paths() };
    await tjs.writeFile(out, new TextEncoder().encode(JSON.stringify(res)));
    return true;
  },
};
export function init(app) { app0 = app; }
'''
PAGE = '''<!doctype html><title>t</title><body>portable test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
const ls = Number(localStorage.getItem('n') ?? 0);
localStorage.setItem('n', ls + 1);
const db = await new Promise((r, j) => { const q = indexedDB.open('d', 1);
  q.onupgradeneeded = () => q.result.createObjectStore('s'); q.onsuccess = () => r(q.result); q.onerror = () => j(q.error); });
const idb = await new Promise((r) => { const q = db.transaction('s').objectStore('s').get('n'); q.onsuccess = () => r(q.result ?? 0); });
await new Promise((r) => { const t = db.transaction('s', 'readwrite'); t.objectStore('s').put(idb + 1, 'n'); t.oncomplete = r; });
localStorage.removeItem('two');
await tiny.win.open('two', { page: 'two.html', width: 200, height: 120 });
for (let i = 0; i < 100 && !localStorage.getItem('two'); i++) await new Promise((r) => setTimeout(r, 50));
await tiny.api.call('step', { ls, idb, two: localStorage.getItem('two') === 'saw ' + (ls + 1) });
</script>'''
TWO = "<!doctype html><script>localStorage.setItem('two', 'saw ' + localStorage.getItem('n'))</script>"

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail)

def out_of(app): return app.parent / ('out-' + app.name + '.json')

def start(app):
    out_of(app).unlink(missing_ok=True)
    return subprocess.Popen([app / 'portabletest'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, start_new_session=True,
                            env={**os.environ, 'TINYJS_PORTABLE_DIR': '/tmp/inherited-must-be-ignored'})

def finish(app, p):
    end = time.time() + 30
    while not out_of(app).exists() and time.time() < end: time.sleep(0.2)
    time.sleep(3)                       # WebKit writes localStorage and cookies lazily
    try: os.killpg(p.pid, signal.SIGTERM)
    except ProcessLookupError: pass
    log = p.communicate(timeout=15)[0]
    time.sleep(1)
    return (json.loads(out_of(app).read_text()) if out_of(app).exists() else {}), log

def run(app): return finish(app, start(app))
counts = lambda r: tuple(r.get(k) for k in ('ls', 'idb', 'cookie', 'store'))
def clean_usual():
    for p in USUAL: shutil.rmtree(p, ignore_errors=True)
    DESKTOP.unlink(missing_ok=True)

def build(proj, portable):
    cfg = {'name': 'portabletest', 'title': TITLE, 'id': ID, 'version': '1.0.0', 'size': '300x200'}
    if portable is not None: cfg['portable'] = portable
    (proj / 'tinyjs.json').write_text(json.dumps(cfg))
    return subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, capture_output=True, text=True)

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-portable-')).resolve()
clean_usual()
try:
    proj = tmp / 'proj'
    (proj / 'src/backend').mkdir(parents=True); (proj / 'src/frontend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN)
    (proj / 'src/frontend/index.html').write_text(PAGE)
    (proj / 'src/frontend/two.html').write_text(TWO)

    for bad in ['', '../x', 'a/', 'x:y', 'resources', 'executables', 'bin', 3]:
        b = build(proj, bad)
        check(f'build rejects {bad!r}', b.returncode != 0 and '"portable"' in (b.stdout + b.stderr), b.stdout + b.stderr)
    b = build(proj, True)
    assert b.returncode == 0, b.stdout + b.stderr
    here = tmp / 'here'; here.mkdir()
    app = here / 'MyApp'; data = here / (TITLE + ' Data')
    shutil.copytree(proj / 'dist', app, symlinks=True)

    r, log = run(app)
    check('no folder: runs', counts(r) == (0, 0, 0, 0), (r, log))
    check('no folder: usual paths', [r.get('paths', {}).get(k) for k in ('data', 'cache', 'logs')] ==
          [str(p) for p in USUAL], r)
    check('no folder: none made', not data.exists() and not (app / 'data').exists())
    check('no folder: .desktop written', DESKTOP.exists())
    check('no folder: inherited TINYJS_PORTABLE_DIR ignored', not Path('/tmp/inherited-must-be-ignored').exists())
    r, log = run(app)
    check('no folder, again: kept', (r.get('ls'), r.get('idb'), r.get('store')) == (1, 1, 1), (r, log))
    # WebKit's default context keeps cookies in memory here: a known gap of the
    # non-portable path (TODO-verify.md), not something "portable" changes.
    if r.get('cookie') != 1: print('NOTE no folder: cookies did not survive a restart (default context)')
    clean_usual()

    data.mkdir(mode=0o755)
    r, log = run(app)
    check('folder: starts empty', counts(r) == (0, 0, 0, 0), (r, log))
    check('folder: paths() inside it', [r.get('paths', {}).get(k) for k in ('data', 'cache', 'logs')] ==
          [str(data), str(data / 'Cache'), str(data / 'Logs')], r)
    check('folder: store.json, WebKit', (data / 'store.json').exists() and (data / 'WebKit').is_dir(),
          sorted(p.name for p in data.iterdir()))
    check('folder: a second window shares it', r.get('two') is True, r)
    check('folder: private', data.stat().st_mode & 0o777 == 0o700, oct(data.stat().st_mode))
    check('folder: nothing in the usual places', not [p for p in USUAL if p.exists()], [p for p in USUAL if p.exists()])
    check('folder: no .desktop written', not DESKTOP.exists())
    check('folder: nothing inside the app folder', sorted(p.name for p in app.iterdir()) ==
          sorted(p.name for p in (proj / 'dist').iterdir()), sorted(p.name for p in app.iterdir()))

    r, log = run(app)
    check('again: all four kept', counts(r) == (1, 1, 1, 1), (r, log))

    there = tmp / 'there'; here.rename(there)
    app, data = there / app.name, there / data.name
    r, log = run(app)
    check('moved: all four kept', counts(r) == (2, 2, 2, 2), (r, log))

    # An installed copy (no folder beside it) runs at the same time, with its
    # own data: they are different instances.
    inst = tmp / 'installed' / 'MyApp'
    shutil.copytree(app, inst, symlinks=True)
    p1, p2 = start(app), start(inst)
    r1, log1 = finish(app, p1)
    r2, log2 = finish(inst, p2)
    check('beside an installed copy: portable keeps its data', counts(r1) == (3, 3, 3, 3), (r1, log1))
    check('beside an installed copy: installed starts fresh', counts(r2) == (0, 0, 0, 0) and
          r2.get('paths', {}).get('data') == str(USUAL[0]), (r2, log2))
    clean_usual()

    data.chmod(0o500)
    r, log = run(app)
    check('unwritable: falls back', r.get('paths', {}).get('data') == str(USUAL[0]) and counts(r) == (0, 0, 0, 0), (r, log))
    check('unwritable: says so', '"portable" can\'t use' in log, log)
    data.chmod(0o700)
    clean_usual()

    b = build(proj, 'my data')          # a named folder, beside the app's folder
    assert b.returncode == 0, b.stdout + b.stderr
    shutil.rmtree(app); shutil.copytree(proj / 'dist', app, symlinks=True)
    (there / 'my data').mkdir()
    r, log = run(app)
    check('named folder: used', r.get('paths', {}).get('data') == str(there / 'my data') and
          (there / 'my data' / 'store.json').exists(), (r, log))
finally:
    for d in tmp.rglob('*'):
        if d.is_dir(): d.chmod(0o700)
    shutil.rmtree(tmp, ignore_errors=True)
    clean_usual()
print(f'{fails} FAILED' if fails else 'PASS')
sys.exit(bool(fails))
