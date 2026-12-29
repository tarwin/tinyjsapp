// Did the app close properly last time? A built app that exports onError keeps
// a small file in its data folder while it runs, and one left over at the next
// start is reported there as source 'last-run'.
//
// The launcher deletes the file, right before it exits on purpose: a quit, a
// logout, a SIGTERM (RUNFILE in each launcher). Doing it there leaves no gap for
// the system to end us in. When only one of the two processes dies, the other
// adds a line that says so, and that's always reported (a force quit too).
// Without that line both went at once. That's only reported when the computer
// and the desktop session are still the same ones: a power cut isn't the app's
// doing, and at a Linux logout the desktop can end us both before we can tidy up.
const IS_WIN = tjs.env.OS === 'Windows_NT';
const IS_LINUX = !IS_WIN && /linux/i.test(globalThis.navigator?.platform ?? '');
const enc = new TextEncoder(), dec = new TextDecoder();
const FILE = /^\.running-(\d+)\.json$/;
const LOG_READ = 256 * 1024, LOG_KEEP = 8000;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const base = (p) => p.split(/[\\/]/).pop();

// macOS can have two copies of an app open. The other one's file isn't left
// over. Windows and Linux apps are single-instance, and this runs after the
// hand-off, but a second Linux copy is possible without a session folder.
async function alive(pid) {
  if (pid === tjs.pid || IS_WIN) return false;
  try {
    if (IS_LINUX) return base(await tjs.readLink(`/proc/${pid}/exe`)) === base(tjs.exePath);
    const p = tjs.spawn(['/bin/ps', '-o', 'comm=', '-p', String(pid)], { stdin: 'ignore', stdout: 'pipe', stderr: 'ignore' });
    const [name] = await Promise.all([p.stdout.text(), p.wait()]);
    return base(name.trim()) === base(tjs.exePath);
  } catch { return false; }
}

// Linux: the desktop's socket, a new one for every session.
function displaySocket() {
  const { WAYLAND_DISPLAY: way, XDG_RUNTIME_DIR: dir, DISPLAY: x } = tjs.env;
  if (!IS_LINUX) return null;
  if (way) return way.startsWith('/') ? way : dir + '/' + way;
  return /^:\d+/.test(x ?? '') ? '/tmp/.X11-unix/X' + /^:(\d+)/.exec(x)[1] : null;
}
const socketId = (path) => tjs.stat(path).then((s) => `${s.ino} ${Number(s.mtim)}`, () => 'gone');

// The computer or the desktop session of that run is gone.
async function sessionOver({ started, display }) {
  if (started + 1000 < Date.now() - tjs.system.uptime * 1000) return true;
  return !!display && await socketId(display.path) !== display.id;
}

// At logout the desktop can go first, and GTK then ends the launcher with
// _exit(1), which looks just like a crash.
async function displayGone() {
  const sock = displaySocket();
  if (!sock) return false;
  try {
    const c = await tjs.connect('pipe', sock);
    await c.opened;
    c.close();
    return false;
  } catch { return true; }
}

async function tail(path) {
  let f;
  try { f = await tjs.open(path, 'r'); } catch { return ''; }
  try {
    const { size } = await f.stat();
    const buf = new Uint8Array(Math.min(size, LOG_READ));
    const n = await f.read(buf, size - buf.length);
    return dec.decode(buf.subarray(0, n ?? 0));
  } catch { return ''; } finally { await f.close(); }
}

/** The end of what process `pid` logged. log.js starts each run with a line
 *  that ends in its pid. This run's own is there already. */
export async function lastLog(path, pid, self = tjs.pid) {
  if (!path) return '';
  const head = (p) => `, pid ${p}) ---\n`;
  let text = (await tail(path)).replace(/\r\n/g, '\n');
  const own = text.lastIndexOf(head(self));
  if (own >= 0) text = text.slice(0, text.lastIndexOf('\n', own) + 1);
  // Just rotated: the rest is in the older file
  if (!text.includes(head(pid))) text = (await tail(path.replace(/(\.[^./\\]*)?$/, (ext) => '.1' + ext))).replace(/\r\n/g, '\n') + text;
  const from = text.lastIndexOf(head(pid));
  if (from >= 0) text = text.slice(from + head(pid).length);
  text = text.trimEnd();
  if (text.length <= LOG_KEEP) return text;
  text = text.slice(-LOG_KEEP);
  return text.slice(text.indexOf('\n') + 1);   // whole lines
}

/** -> { file, last, forget(), ended(status) }, or null when the folder can't be
 *  written. `last` is the run that didn't end properly, or null. */
export async function startRun({ dir, version, log = null }) {
  const file = `${dir}/.running-${tjs.pid}.json`;
  const info = { pid: tjs.pid, version, started: Date.now() };
  const path = displaySocket();
  if (path) info.display = { path, id: await socketId(path) };
  let last = null;
  try {
    await tjs.makeDir(dir, { recursive: true }).catch(() => {});
    for await (const e of await tjs.readDir(dir)) {
      const pid = Number(FILE.exec(e.name)?.[1]);
      if (!pid || await alive(pid)) continue;
      const path = dir + '/' + e.name;
      const was = {};
      // A line each. One can be cut off
      for (const line of dec.decode(await tjs.readFile(path)).split('\n')) try { Object.assign(was, JSON.parse(line)); } catch {}
      await tjs.remove(path);   // before anything is reported, or a crash in onError would repeat for ever
      if (!(was.started > 0) || (!was.reason && await sessionOver(was))) continue;
      if (!last || was.started > last.started) {
        last = { pid, version: String(was.version ?? ''), started: was.started, reason: String(was.reason ?? '') };
      }
    }
    await tjs.writeFile(file, enc.encode(JSON.stringify(info)));
  } catch (e) {
    console.error(`tinyjs: can't keep track of how the app closes in ${dir}:`, e?.message ?? e);
    return null;
  }
  if (last) last.log = await lastLog(log, last.pid).catch(() => '');
  const forget = () => tjs.remove(file).catch(() => {});
  return {
    file, last, forget,
    // The launcher is gone. `status` is null in a macOS .app, whose launcher
    // isn't our child.
    async ended(status) {
      const there = () => tjs.stat(file).then(() => true, () => false);
      if (!(await there())) return;
      if (status && !status.term_signal && !status.exit_status) return forget();
      if (IS_LINUX) {
        if (await displayGone()) return forget();
        await sleep(300);
        if (await displayGone()) return forget();
      }
      const reason = 'the window process ' + (status?.term_signal ? 'was killed by ' + status.term_signal
        : status?.exit_status ? 'exited with status ' + status.exit_status : 'ended unexpectedly');
      // 'r+' doesn't bring back a file that's gone by now
      try {
        const f = await tjs.open(file, 'r+');
        try { await f.write(enc.encode('\n' + JSON.stringify({ reason })), (await f.stat()).size); } finally { await f.close(); }
      } catch {}
    },
  };
}
