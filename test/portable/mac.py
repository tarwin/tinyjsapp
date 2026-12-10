#!/usr/bin/env python3
"""macOS: a packaged app with "portable" keeps everything in the folder beside it.

    python3 test/portable/mac.py        (opens a small window four times)

Builds an app in a temp folder and runs it without its data folder, with it,
after moving both elsewhere, and with the folder unwritable. Each run the page
counts up in localStorage, IndexedDB, a cookie and tiny.store.
"""
import json, os, shutil, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ID = 'app.tinyjs.test.portable' + str(os.getpid())
TITLE = 'Portable Test ' + str(os.getpid())
HOME = Path.home() / 'Library'
USUAL = [HOME / 'Application Support' / ID, HOME / 'WebKit' / ID, HOME / 'Caches' / ID, HOME / 'Logs' / ID,
         HOME / 'HTTPStorages' / ID, HOME / 'HTTPStorages' / (ID + '.binarycookies')]

MAIN = '''
export const api = {
  async step(page) {
    const n = (await app0.store.get('n')) ?? 0;
    await app0.store.set('n', n + 1);
    const jar = await app0.cookies.get({ name: 'n' });
    await app0.cookies.set({ name: 'n', value: String(Number(jar[0]?.value ?? 0) + 1),
                             domain: 'example.com', path: '/', expires: Date.now() + 864e5 });
    const paths = await app0.paths();
    const out = { ...page, store: n, cookie: Number(jar[0]?.value ?? 0), paths };
    await tjs.writeFile(OUT, new TextEncoder().encode(JSON.stringify(out)));
    return true;
  },
};
let app0;
const OUT = %s;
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

def run(app, out):
    out.unlink(missing_ok=True)
    exe = next(p for p in (app / 'Contents/MacOS').iterdir() if p.name != 'tjs')
    p = subprocess.Popen([exe], stderr=subprocess.PIPE, text=True,
                         env={**os.environ, 'TINYJS_PORTABLE_DIR': '/tmp/inherited-must-be-ignored'})
    end = time.time() + 30
    while not out.exists() and time.time() < end: time.sleep(0.2)
    time.sleep(3)                       # WebKit writes localStorage and cookies lazily
    p.terminate()
    err = p.communicate(timeout=15)[0 + 1]
    time.sleep(1)
    return (json.loads(out.read_text()) if out.exists() else {}), err

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-portable-')).resolve()
try:
    proj, out = tmp / 'proj', tmp / 'out.json'
    (proj / 'src/backend').mkdir(parents=True); (proj / 'src/frontend').mkdir()
    (proj / 'tinyjs.json').write_text(json.dumps(
        {'name': 'portabletest', 'title': TITLE, 'id': ID, 'version': '1.0.0', 'size': '300x200', 'portable': True}))
    (proj / 'src/backend/main.js').write_text(MAIN % json.dumps(str(out)))
    (proj / 'src/frontend/index.html').write_text(PAGE)
    (proj / 'src/frontend/two.html').write_text(TWO)
    b = subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, capture_output=True, text=True)
    assert b.returncode == 0, b.stdout + b.stderr
    here = tmp / 'here'; here.mkdir()
    app = here / (TITLE + '.app'); data = here / (TITLE + ' Data')
    shutil.copytree(proj / 'dist' / app.name, app, symlinks=True)
    counts = lambda r: tuple(r.get(k) for k in ('ls', 'idb', 'cookie', 'store'))

    r, err = run(app, out)
    check('no folder: runs', counts(r) == (0, 0, 0, 0), (r, err))
    check('no folder: usual paths', r.get('paths', {}).get('data') == str(USUAL[0]), r)
    check('no folder: none made', not data.exists())
    for p in USUAL: shutil.rmtree(p, ignore_errors=True) if p.is_dir() else p.unlink(missing_ok=True)

    data.mkdir()
    r, err = run(app, out)
    check('folder: starts empty', counts(r) == (0, 0, 0, 0), (r, err))
    check('folder: paths() inside it', [r['paths'][k] for k in ('data', 'cache', 'logs')] ==
          [str(data), str(data / 'Cache'), str(data / 'Logs')], r)
    check('folder: store.json, WebKit', (data / 'store.json').exists() and (data / 'WebKit').is_dir(), list(data.iterdir()))
    check('folder: a second window shares it', r.get('two') is True, r)
    check('folder: private', data.stat().st_mode & 0o777 == 0o700, oct(data.stat().st_mode))
    check('folder: nothing in ~/Library', not [p for p in USUAL if p.exists()], [p for p in USUAL if p.exists()])
    check('bundle signature intact', subprocess.run(['codesign', '--verify', '--deep', '--strict', app]).returncode == 0)

    there = tmp / 'there'; here.rename(there)
    app, data = there / app.name, there / data.name
    r, err = run(app, out)
    check('moved: all four kept', counts(r) == (1, 1, 1, 1), (r, err))

    data.chmod(0o500)
    r, err = run(app, out)
    check('unwritable: falls back', r.get('paths', {}).get('data') == str(USUAL[0]) and counts(r) == (0, 0, 0, 0), (r, err))
    check('unwritable: says so', '"portable" can\'t use' in err, err)
    data.chmod(0o700)
finally:
    shutil.rmtree(tmp, ignore_errors=True)
    for p in USUAL: shutil.rmtree(p, ignore_errors=True) if p.is_dir() else p.unlink(missing_ok=True)
print(f'{fails} FAILED' if fails else 'PASS')
sys.exit(bool(fails))
