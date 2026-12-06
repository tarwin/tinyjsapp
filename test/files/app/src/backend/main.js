// tiny.files test app backend: makes a scratch tree (with symlinks that
// point out of it), grants parts of it to the page, and prints the page's
// results as `files: <KIND> …` lines in the dev console.
const out = (k, m) => console.log(`files: ${k} ${m}`);
const ROOT = (tjs.env.TINYJS_FILES_DIR || tjs.env.FILES_TEST_DIR || tjs.tmpDir + '/tinyfiles-test-' + Date.now()).replace(/\/+$/, '');

async function mkdirp(p) { try { await tjs.makeDir(p, { recursive: true }); } catch {} }
async function write(p, s) {
  const f = await tjs.open(p, 'w');
  await f.write(new TextEncoder().encode(s));
  await f.close();
}

// a link to a folder: a symlink, or on Windows without Developer Mode (no
// symlink privilege) a directory junction, which any user can make
async function dirLink(target, at) {
  try { await tjs.symlink(target, at); return true; } catch {}
  if (tjs.env.OS !== 'Windows_NT') return false;
  try { await tjs.symlink(target, at, { type: 'junction' }); return true; } catch { return false; }
}

export const api = {
  async setup(_p, app, m) {
    const win = m?.window || 'main';
    const S = ROOT + '/scratch';
    await mkdirp(S + '/ro');
    await write(S + '/ro/readme.txt', 'read only\n');
    await write(S + '/one.txt', 'one file\n');
    await write(ROOT + '/outside.txt', 'outside the grant\n');
    // a sibling a file grant must never overwrite by renaming onto it
    await write(S + '/sibling.txt', 'sibling\n');
    // links inside the grant that lead out of it: never followed. Windows
    // makes symlinks only with Developer Mode (or as admin); a directory
    // junction needs neither, and is the escape a hostile Windows app would
    // reach for, so 'up' falls back to one there.
    const links = { up: await dirLink(ROOT, S + '/up'), file: false };
    try { await tjs.symlink(ROOT + '/outside.txt', S + '/outside-link.txt'); links.file = true; } catch {}
    return {
      links,
      phase: tjs.env.TINYJS_FILES_PHASE || tjs.env.FILES_TEST_PHASE || 'main',
      durable: tjs.env.TINYJS_FILES_DURABLE || 'wal',
      debug: !!tjs.env.TINYJS_FILES_DEBUG,
      root: ROOT,
      rw: await app.files.grant(win, S, { kind: 'directory', mode: 'readwrite' }),
      ro: await app.files.grant(win, S + '/ro', { kind: 'directory', mode: 'read' }),
      one: await app.files.grant(win, S + '/one.txt', { kind: 'file', mode: 'readwrite' }),
    };
  },
  // ground truth, read by the backend
  async readText({ path }) {
    try { return new TextDecoder().decode(await tjs.readFile(ROOT + '/' + path)); } catch { return null; }
  },
  async digest({ path }) {
    const b = await tjs.readFile(ROOT + '/' + path);
    const h = new Uint8Array(await crypto.subtle.digest('SHA-256', b));
    return { size: b.length, sha: Array.from(h.slice(0, 8), (x) => x.toString(16).padStart(2, '0')).join('') };
  },
  async exists({ path }) { try { await tjs.stat(ROOT + '/' + path); return true; } catch { return false; } },
  // changes made outside the page, for the FileSystemObserver checks
  async outside({ op, path, to, text }) {
    const p = ROOT + '/' + path;
    if (op === 'write') await write(p, text ?? '');
    else if (op === 'mkdir') await mkdirp(p);
    else if (op === 'rename') await tjs.rename(p, ROOT + '/' + to);
    else if (op === 'remove') await tjs.remove(p);
    else if (op === 'link') return dirLink(ROOT + '/' + to, p);
    else if (op === 'swaplink') {
      // replace a folder the page holds a handle into with a link out of
      // the grant (a symlink, or a junction on Windows without Developer Mode)
      await tjs.remove(p);
      return dirLink(ROOT, p);
    }
    return true;
  },
  line([k, msg]) { out(k, msg); return true; },
  report() { out('INFO', 'done'); return true; },
};
