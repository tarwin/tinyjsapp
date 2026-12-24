#!/usr/bin/env python3
"""macOS: a packaged app with "logFile" logs from its first line to its last.

    python3 test/log-file/mac.py        (opens a small window a few times)

Builds an app in a temp folder and runs the .app (whose launcher opens the
log) and the bare binary (which opens it itself), with crashes at load and in
a timer, with a portable folder, over the size cap, and with the option off.
"""
import json, os, plistlib, shutil, subprocess, sys, tempfile, time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ID = 'app.tinyjs.test.log' + str(os.getpid())
TITLE = 'Log Test ' + str(os.getpid())
LIB = Path.home() / 'Library'
LOGS = LIB / 'Logs' / ID
USUAL = [LOGS] + [LIB / d / ID for d in ('Application Support', 'WebKit', 'Caches', 'HTTPStorages')]
MAIN = '''
console.log('module loads');
if (tjs.env.CRASH === 'load') throw new Error('load boom');
export const api = { done() { if (tjs.env.CRASH !== 'timer') setTimeout(() => app0.quit(), 200); return true; } };
let app0;
export async function init(app) {
  app0 = app;
  console.log('logs in ' + (await app.paths()).logs);
  await tjs.spawn(['/bin/echo', 'from a child']).wait();
  if (tjs.env.CRASH === 'timer') setTimeout(() => { throw new Error('timer boom'); }, 300);
}
'''
PAGE = '''<!doctype html><title>t</title>log test<script type="module">
while (!window.tiny?.api) await new Promise((r) => setTimeout(r, 50));
await tiny.log('from the page');
await tiny.api.call('done');
</script>'''

fails = 0
def check(name, ok, detail=''):
    global fails
    fails += not ok
    print('ok  ' if ok else 'FAIL', name, '' if ok else detail, flush=True)

def run(exe, **env):
    """-> (exit code, what still came out on stdout/stderr)"""
    p = subprocess.run([str(exe)], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                       text=True, timeout=40, env={**os.environ, **env})
    return p.returncode, p.stdout

def run_until(exe, log, word, **env):
    """For a crash at load: the launcher stays up when tjs dies before connecting."""
    p = subprocess.Popen([str(exe)], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, env={**os.environ, **env})
    end = time.time() + 15
    while time.time() < end and not (log.exists() and word in log.read_text()):
        time.sleep(0.1)
    time.sleep(0.5)
    p.terminate(); p.wait()

def build(proj, **cfg):
    (proj / 'tinyjs.json').write_text(json.dumps({'name': 'logtest', 'title': TITLE, 'id': ID,
                                                  'version': '1.0.0', 'size': '240x140', **cfg}))
    subprocess.run([ROOT / 'tinyjs', 'build'], cwd=proj, check=True, stdout=subprocess.DEVNULL)

tmp = Path(tempfile.mkdtemp(prefix='tinyjs-log-'))
try:
    proj = tmp / 'p'
    (proj / 'src/frontend').mkdir(parents=True)
    (proj / 'src/backend').mkdir()
    (proj / 'src/backend/main.js').write_text(MAIN)
    (proj / 'src/frontend/index.html').write_text(PAGE)
    build(proj, logFile=True, portable=True)
    app = proj / 'dist' / (TITLE + '.app')
    exe = app / 'Contents/MacOS/logtest'
    log = LOGS / 'app.log'
    fresh = lambda: log.unlink(missing_ok=True)

    LOGS.mkdir(parents=True)
    log.write_bytes(b'x' * (5 * 1024 * 1024 + 1))
    code, out = run(exe, TINYJS_LOG_FILE=str(tmp / 'evil.log'))
    text = log.read_text()
    check('.app: over the cap, moved to app.1.log', (LOGS / 'app.1.log').stat().st_size > 5 * 1024 * 1024 and len(text) < 100000)
    for want in ['--- ', 'module loads', f'logs in {LOGS}', 'from a child', '[web] from the page']:
        check(f'.app: {want!r}', text.count(want) >= 1, text)
    check('.app: nothing on stdout', out == '', out)
    check('.app: private', log.stat().st_mode & 0o777 == 0o600)
    check('.app: inherited TINYJS_LOG_FILE ignored', not (tmp / 'evil.log').exists())

    fresh(); run_until(exe, log, 'load boom', CRASH='load'); text = log.read_text()
    check('.app: load crash', text.count('load boom') == 1 and '    at ' in text, text)
    fresh(); run(exe, CRASH='timer'); text = log.read_text()
    check('.app: timer crash', text.count('timer boom') == 1 and '    at ' in text, text)

    data = proj / 'dist' / (TITLE + ' Data')
    data.mkdir(); fresh(); run(exe)
    check('.app: portable', 'from the page' in (data / 'Logs/app.log').read_text() and not log.exists())
    shutil.rmtree(data)

    fresh(); code, out = run(proj / 'dist/logtest'); text = log.read_text()
    check('bare binary', 'from the page' in text and 'from a child' in text and 'module loads' not in out, out + text)
    fresh(); run(proj / 'dist/logtest', CRASH='load')
    check('bare binary: load crash', log.read_text().count('load boom') == 1)

    build(proj, logFile='my log.txt')
    run(exe)
    check('a named file', 'from the page' in (LOGS / 'my log.txt').read_text())
    build(proj)
    fresh(); code, out = run(exe)
    check('off: stdout as before, no file', 'from the page' in out and not log.exists(), out)
    check('off: not in Info.plist', 'TinyjsLogFile' not in plistlib.loads((app / 'Contents/Info.plist').read_bytes()))
finally:
    shutil.rmtree(tmp, ignore_errors=True)
    for d in USUAL:
        shutil.rmtree(d, ignore_errors=True)
print('FAILED' if fails else 'all passed')
sys.exit(1 if fails else 0)
