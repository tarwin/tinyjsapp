// tinyjs.json "logFile": what a built app's backend prints goes to a file in
// app.paths().logs (#134). The generated entry awaits startLog() and only then
// imports the app, so failures while the app's own modules load are logged too.
//
// macOS .app: the launcher has already pointed its own stdout/stderr, which
//   this process inherits, at the file (log_setup in launcher-macos.cc).
// Linux, bare macOS binary: this process is the first one, so it redirects
//   fds 1 and 2 itself; the launcher and other children inherit them.
// Windows: tjs.exe has a private, statically linked C runtime, so no dup2 we
//   can call reaches its stdout, and a double-clicked app has none to begin
//   with. console.*, unhandled rejections, throws in timers and (through the
//   bridge) the launcher's stderr are written to the file here instead. Not
//   caught: a native crash's own message, and children that inherit stdio.
import { dlopen } from 'tjs:ffi';
import { inspect } from 'tjs:utils';
import { bundlePath } from './update.js';
import { logsDir, portableDataDir } from './bridge.js';

const IS_WIN = tjs.env.OS === 'Windows_NT';
const IS_LINUX = !IS_WIN && /linux/i.test(globalThis.navigator?.platform ?? '');
export const MAX_BYTES = 5 * 1024 * 1024;
const enc = new TextEncoder();

export const oldLogPath = (path) => path.replace(/(\.[^./\\]*)?$/, (ext) => '.1' + ext);

// Copy, then empty in place, rather than rename: other processes (the
// launcher, a second copy of the app about to hand over) hold the file open,
// and appending writers just carry on at the new end. A line printed between
// the two steps can be lost.
export async function rotate(path, max = MAX_BYTES) {
  try {
    if ((await tjs.stat(path)).size <= max) return false;
    await tjs.copyFile(path, oldLogPath(path));
    const f = await tjs.open(path, 'r+');
    try { await f.truncate(0); } finally { await f.close(); }
    return true;
  } catch { return false; }
}

// Both return a synchronous write: after an uncaught error the process is gone
// before an async one would land.
function openPosix(path, redirect) {
  const { symbols: c } = dlopen(IS_LINUX ? 'libc.so.6' : '/usr/lib/libSystem.B.dylib', {
    // fopen, not open: open is variadic, which arm64 macOS calls differently
    fopen: { args: ['cstring', 'cstring'], returns: 'ptr' },
    fileno: { args: ['ptr'], returns: 'i32' },
    fchmod: { args: ['i32', 'u32'], returns: 'i32' },
    dup2: { args: ['i32', 'i32'], returns: 'i32' },
    write: { args: ['i32', 'buffer', 'u64'], returns: 'i64' },
  });
  const file = c.fopen(path, 'ae');
  if (!file) throw new Error('could not open it');
  const fd = c.fileno(file);
  c.fchmod(fd, 0o600);
  if (redirect && (c.dup2(fd, 1) < 0 || c.dup2(fd, 2) < 0)) throw new Error('could not redirect to it');
  return (bytes) => { c.write(fd, bytes, bytes.length); };
}

function openWindows(path) {
  const { symbols: k } = dlopen('kernel32.dll', {
    CreateFileW: { args: ['buffer', 'u32', 'u32', 'ptr', 'u32', 'u32', 'ptr'], returns: 'i64' },
    WriteFile: { args: ['i64', 'buffer', 'u32', 'buffer', 'ptr'], returns: 'i32' },
  });
  const wide = new Uint16Array(path.length + 1);
  for (let i = 0; i < path.length; i++) wide[i] = path.charCodeAt(i);
  // FILE_APPEND_DATA; share read|write|delete; OPEN_ALWAYS; FILE_ATTRIBUTE_NORMAL
  const h = k.CreateFileW(new Uint8Array(wide.buffer), 0x4, 0x7, null, 4, 0x80, null);
  if (Number(h) === -1) throw new Error('could not open it');
  const wrote = new Uint8Array(4);
  return (bytes) => { k.WriteFile(h, bytes, bytes.length, wrote, null); };
}

function hookOutput(write) {
  globalThis.console = tjs.createConsole({
    clearConsole() {},
    printer(level, args, { indent = 0 } = {}) {
      const text = args.map((a) => (typeof a === 'string' ? a : inspect(a))).join(' ');
      write(enc.encode(' '.repeat(indent * 2) + text + '\n'));
    },
  });
  // txiki reports a throw in a timer straight to the C stderr and exits,
  // without an 'error' event: note it on the way past.
  const noting = (fn) => typeof fn !== 'function' ? fn : function (...args) {
    try { return fn.apply(this, args); } catch (e) { console.error('Uncaught', e); throw e; }
  };
  for (const name of ['setTimeout', 'setInterval', 'queueMicrotask']) {
    const real = globalThis[name];
    globalThis[name] = (fn, ...rest) => real(noting(fn), ...rest);
  }
  globalThis.addEventListener('unhandledrejection', (e) => console.error('Unhandled rejection', e.reason));
}

/** Resolves { path, write }: write is set only where output is hooked rather
 *  than redirected (Windows), for the bridge to add the launcher's stderr.
 *  Never throws: an app that can't log still has to start. `dir` and `hook`
 *  are for test/log-file/check.js. */
export async function startLog({ file, id, title, version, tinyjsVersion, portable, dir = null, hook = IS_WIN }) {
  let path = null;
  let write = null;
  try {
    const bundle = await bundlePath();
    if (!dir && bundle && !IS_WIN && !IS_LINUX) {
      path = tjs.env.TINYJS_LOG_FILE || null;   // the launcher's; unset if it couldn't
      if (!path) return { path, write };
    } else {
      dir ??= logsDir(id, IS_WIN || IS_LINUX ? await portableDataDir(bundle, portable, { title }) : null);
      await tjs.makeDir(dir, { recursive: true }).catch(() => {});   // an existing one is fine
      path = dir + '/' + file;
      const w = IS_WIN ? openWindows(path) : openPosix(path, !hook);
      if (hook) { hookOutput(w); write = w; }
    }
  } catch (e) {
    console.error(`tinyjs: "logFile" can't use ${path ?? file} (${e?.message ?? e}); not logging to a file`);
    return { path: null, write: null };
  }
  await rotate(path);
  setInterval(() => rotate(path), 60_000);
  console.log(`--- ${new Date().toISOString()} ${title} ${version} (tinyjs ${tinyjsVersion}, pid ${tjs.pid}) ---`);
  return { path, write };
}
