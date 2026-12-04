// tiny.files test app backend: makes a scratch tree (with symlinks that
// point out of it), grants parts of it to the page, and prints the page's
// results as `files: <KIND> …` lines in the dev console.
const out = (k, m) => console.log(`files: ${k} ${m}`);
const ROOT = (tjs.env.TINYJS_FILES_DIR || tjs.tmpDir + '/tinyfiles-test-' + Date.now()).replace(/\/+$/, '');

async function mkdirp(p) { try { await tjs.makeDir(p, { recursive: true }); } catch {} }
async function write(p, s) {
  const f = await tjs.open(p, 'w');
  await f.write(new TextEncoder().encode(s));
  await f.close();
}

export const api = {
  async setup(_p, app, m) {
    const win = m?.window || 'main';
    const S = ROOT + '/scratch';
    await mkdirp(S + '/ro');
    await write(S + '/ro/readme.txt', 'read only\n');
    await write(S + '/one.txt', 'one file\n');
    await write(ROOT + '/outside.txt', 'outside the grant\n');
    // links inside the grant that lead out of it: never followed
    try { await tjs.symlink(ROOT, S + '/up'); } catch {}
    try { await tjs.symlink(ROOT + '/outside.txt', S + '/outside-link.txt'); } catch {}
    return {
      phase: tjs.env.TINYJS_FILES_PHASE || 'main',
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
    return true;
  },
  line([k, msg]) { out(k, msg); return true; },
  report() { out('INFO', 'done'); return true; },
};
