// Copies of built apps in ~/.tjs/tpk_cache. Apps built with tinyjs 0.85.0 and
// older hold their files in a zip inside the exe, and txiki.js unpacks it there
// on first start: a new folder for every build, which nothing ever removed
// (#135). Builds don't unpack any more (app-files/, see cmdBuild in cli.js), so
// this only clears what older ones left. An app does its own at start,
// `tinyjs build` the project's, `tinyjs clean-cache` all of them.
//
// Only copies of tinyjs apps go, never another txiki.js program's, and never
// one whose app is running: its pages load from there. Nor one the app saved
// data in. txiki ran an unpacked app with $TJS_HOME set to its copy, so the
// backend's localStorage is a file in there, and the only one. (So an update,
// being a new build, started with an empty localStorage. carryOver() below.)
// Any other copy is safe to remove: the old app unpacks itself again.
const IS_WIN = tjs.env.OS === 'Windows_NT';
const IS_LINUX = !IS_WIN && /linux/i.test(globalThis.navigator?.platform ?? '');
const dec = new TextDecoder();

const cacheDir = (home) => home + '/.tjs/tpk_cache';

async function names(dir) {
  const out = [];
  try { for await (const e of await tjs.readDir(dir)) out.push(e); } catch {}
  return out;
}
const text = (p) => tjs.readFile(p).then((b) => dec.decode(b), () => null);

const mtime = (p) => tjs.stat(p).then((s) => Number(s.mtim ?? 0), () => null);
const has = async (p) => (await mtime(p)) !== null;

// txiki starts a cookies.txt on any network use: only a heading unless a fetch
// asked for `credentials: 'include'`.
async function hasCookies(jar) {
  const s = await text(jar);
  if (s === null) return await has(jar);   // unreadable: assume so
  return !/^(#[^\n]*\n|\s)*$/.test(s) || /^#HttpOnly_/m.test(s);
}

// A copy, then any inside it: an app that updated itself passed its own folder
// on as TJS_HOME, so the new version unpacked in there.
async function* nested(dir) {
  yield dir;
  for (const e of await names(dir + '/tpk_cache')) if (e.isDirectory && !e.isSymbolicLink) yield* nested(dir + '/tpk_cache/' + e.name);
}
async function holdsData(dir) {
  for await (const d of nested(dir)) if (await has(d + '/localStorage.db') || await hasCookies(d + '/cookies.txt')) return true;
  return false;
}

/** [{ dir, build, id, title, version, data }], tinyjs apps only. `data`: the
 *  app saved something in it. */
export async function findUnpacked(home = tjs.homeDir) {
  const found = [];
  for (const e of await names(cacheDir(home))) {
    // A link is somebody else's idea; follow nothing.
    if (e.isSymbolicLink || !e.isDirectory || !/^[0-9a-f]{32}$/.test(e.name)) continue;
    const dir = cacheDir(home) + '/' + e.name;
    const entry = await text(dir + '/entry.js');
    if (!entry || !/^import \{ createApp \} from '\.\/bridge\.js';$/m.test(entry)) continue;
    // generateBuild writes one JSON value per line
    const value = (key) => {
      const m = entry.match(new RegExp('^  ' + key + ': ("(?:[^"\\\\]|\\\\.)*"),$', 'm'));
      try { return m ? JSON.parse(m[1]) : null; } catch { return null; }
    };
    found.push({ dir, build: e.name, id: value('id'), title: value('title'), version: value('version'), data: await holdsData(dir) });
  }
  return found;
}

/** The build id an exe unpacks as, or null. The layout is in txiki's
 *  run-main/tpk.js: … id (32) sha256 (32) zip (N) N (8) "TPK\0". */
export async function buildIdOf(exe) {
  let f;
  try { f = await tjs.open(exe, 'r'); } catch { return null; }
  try {
    const size = (await f.stat()).size;
    const end = new Uint8Array(12);
    await f.read(end, size - 12);
    if (dec.decode(end.subarray(8)) !== 'TPK\0') return null;
    const zip = Number(new DataView(end.buffer).getBigUint64(0, true));
    const id = new Uint8Array(32);
    await f.read(id, size - 12 - zip - 64);
    const s = dec.decode(id);
    return /^[0-9a-f]{32}$/.test(s) ? s : null;
  } catch { return null; } finally { await f.close().catch(() => {}); }
}

async function output(argv) {
  const p = tjs.spawn(argv, { stdin: 'ignore', stdout: 'pipe', stderr: 'ignore' });
  let out = '';
  const d = new TextDecoder();
  for (const r = p.stdout.getReader(); ;) {
    const { value, done } = await r.read();
    if (done) break;
    out += d.decode(value, { stream: true });
  }
  return { out, code: (await p.wait()).exit_status };
}

/** Build ids of every app this user has running, or null when that can't be
 *  found out (then nothing may be removed). `launcher`: launcher.exe, which
 *  lists the processes on Windows. */
export async function runningBuilds(launcher) {
  const exes = new Set();
  try {
    if (IS_LINUX) {
      // Read through /proc, which also works for an exe an update has replaced.
      for (const e of await names('/proc')) if (/^\d+$/.test(e.name)) exes.add('/proc/' + e.name + '/exe');
    } else if (IS_WIN) {
      const { out, code } = await output([launcher, '--running-exes']);
      if (code !== 0) return null; // a launcher from before the flag
      for (const line of out.split(/\r?\n/)) if (line) exes.add(line);
    } else {
      // Not ps: it shows the path as it was typed, which can be relative.
      const { out } = await output(['/usr/sbin/lsof', '-a', '-u', String(tjs.system.userInfo.userId), '-d', 'txt', '-Fpn']);
      let first = false;
      for (const line of out.split('\n')) {
        if (line[0] === 'p') first = true;
        else if (line[0] === 'n' && first) { exes.add(line.slice(1)); first = false; }
      }
    }
  } catch { return null; }
  if (!exes.size) return null;
  const ids = new Set();
  for (const exe of exes) {
    const id = await buildIdOf(exe);
    if (id) ids.add(id);
  }
  return ids;
}

async function holdsRunning(copy, running) {
  for await (const d of nested(copy.dir)) if (running.has(d.replace(/.*\//, ''))) return true;
  return false;
}

/** The backend's localStorage from the last older version used, copied to
 *  `dataDir` unless there is one already. Runs before any of the app's code
 *  (loaderSource in cli.js). `updated`: the version that updated us started
 *  this one, and may still be saving on its way out. `shared`: for `tinyjs dev`,
 *  which kept it in ~/.tjs with every other app's (tjs_home_setup in
 *  launcher-macos.cc does the same for a .app). Never cookies: nothing says
 *  which app one belongs to, and a login should only go out from its own. */
export async function carryOver(id, dataDir, { updated = false, launcher = null, home = tjs.homeDir, shared = false } = {}) {
  const to = dataDir + '/localStorage.db';
  if (await has(to)) return null;
  let last = shared && await has(home + '/.tjs/localStorage.db') ? { dir: home + '/.tjs' } : null;
  if (!shared) for (const c of await findUnpacked(home)) {
    if (c.id !== id || !c.data) continue;
    for await (const dir of nested(c.dir)) {
      const at = await mtime(dir + '/localStorage.db');
      if (at !== null && (!last || at > last.at)) last = { dir, at, build: dir.replace(/.*\//, '') };
    }
  }
  if (!last) return null;
  for (let i = 0; updated && i < 25 && (await runningBuilds(launcher))?.has(last.build); i++) await new Promise((r) => setTimeout(r, 200));
  // SQLite's journal is there only after a crash; the file needs it then
  for (const end of ['-journal', '']) {
    const bytes = await tjs.readFile(last.dir + '/localStorage.db' + end).catch(() => null);
    if (!bytes) continue;
    await tjs.writeFile(to + '.part', bytes);
    await tjs.rename(to + '.part', to + end);
  }
  return last.dir;
}

export async function folderSize(dir) {
  let n = 0;
  for (const e of await names(dir)) {
    if (e.isSymbolicLink) continue;
    if (e.isDirectory) n += await folderSize(dir + '/' + e.name);
    else n += await tjs.stat(dir + '/' + e.name).then((s) => s.size, () => 0);
  }
  return n;
}

// tjs.remove() deletes a folder with everything in it, `recursive` or not, so
// "only when it's empty" has to look first.
async function removeEmpty(dir) {
  try {
    if ((await tjs.lstat(dir)).isSymbolicLink) return false;
    for await (const _ of await tjs.readDir(dir)) return false;
    await tjs.remove(dir);
    return true;
  } catch { return false; }
}
const removeAll = (dir) => tjs.remove(dir, { recursive: true }).catch(() => {});

/** ~/.tjs itself, when there's nothing in it: txiki makes it for every program.
 *  A portable app does this as it quits. */
export async function tidyHome(home = tjs.homeDir) {
  const dir = home + '/.tjs';
  await removeEmpty(dir + '/tpk_cache');
  const left = (await names(dir)).map((e) => e.name);
  if (left.length === 1 && left[0] === 'cookies.txt' && !(await hasCookies(dir + '/cookies.txt'))) await tjs.remove(dir + '/cookies.txt').catch(() => {});
  await removeEmpty(dir);
}

/** Removes the copies `id` left, or every tinyjs app's without one. Resolves
 *  { removed, kept, unknown }: kept have `data` or are running, and unknown is
 *  true when nothing could tell what runs, so nothing was touched. */
export async function removeUnpacked({ id = null, launcher = null, home = tjs.homeDir, running = undefined } = {}) {
  const cache = cacheDir(home);
  const copies = (await findUnpacked(home)).filter((c) => id === null || c.id === id);
  const removed = [], kept = [];
  if (copies.length) {
    running = running === undefined ? await runningBuilds(launcher) : running;
    if (!running) return { removed, kept: copies, unknown: true };
    for (const c of copies) {
      if (c.data || await holdsRunning(c, running)) { kept.push(c); continue; }
      // Out of the way in one step: an app started right now would otherwise
      // find half a folder and refuse to start until someone deleted it.
      const aside = cache + '/.removing-' + c.build;
      try { await tjs.rename(c.dir, aside); } catch { kept.push(c); continue; }
      await removeAll(aside);
      removed.push(c);
    }
  }
  // One a crash or a power cut left half done
  for (const e of await names(cache)) if (e.name.startsWith('.removing-')) await removeAll(cache + '/' + e.name);
  await tidyHome(home);
  return { removed, kept, unknown: false };
}
