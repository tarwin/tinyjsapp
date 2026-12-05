// tiny.files in a Worker: sync access handles, the spec's locks,
// syncDirectory, install() + navigator.storage.getDirectory().
import { files } from '/__tiny/files.js';

const line = (k, m) => postMessage({ line: [k, m] });
const check = (ok, m) => line(ok ? 'PASS' : 'FAIL', m);
const throws = (label, fn, name) => {
  try { fn(); check(false, `${label}: no throw, wanted ${name}`); }
  catch (e) { check(e?.name === name, `${label}: ${e?.name} (${e?.message})`); }
};
const rejects = async (label, p, name) => {
  try { await p; check(false, `${label}: resolved, wanted ${name}`); }
  catch (e) { check(e?.name === name, `${label}: ${e?.name} (${e?.message})`); }
};

onmessage = async (e) => {
  try {
    const rw = files.fromMessage(e.data.rw);
    check(rw instanceof files.FileSystemDirectoryHandle && rw.name === 'scratch', 'fromMessage: the directory handle');

    // sync access handle
    const fh = await rw.getFileHandle('sync.bin', { create: true });
    const h = await fh.createSyncAccessHandle();
    const a = new Uint8Array(8192).map((_, i) => i & 255);
    check(h.write(a) === 8192 && h.write(a) === 8192, 'write() twice at the cursor');
    check(h.getSize() === 16384, 'getSize 16384');
    const b = new Uint8Array(100);
    check(h.read(b, { at: 8192 + 5 }) === 100 && b[0] === 5 && b[99] === 104, 'read({at})');
    h.truncate(10000);
    check(h.getSize() === 10000, 'truncate');
    const big = new Uint8Array(20000);
    check(h.read(big, { at: 0 }) === 10000, 'read past the end returns what is there');
    h.flush();
    // the spec's locks: readwrite is exclusive
    await rejects('second createSyncAccessHandle', fh.createSyncAccessHandle(), 'NoModificationAllowedError');
    await rejects('createWritable while a sync handle is open', fh.createWritable(), 'NoModificationAllowedError');
    await rejects('removeEntry while locked', rw.removeEntry('sync.bin'), 'NoModificationAllowedError');
    h.close();
    throws('use after close', () => h.getSize(), 'InvalidStateError');
    const h2 = await fh.createSyncAccessHandle({ mode: 'read-only' });
    const h3 = await fh.createSyncAccessHandle({ mode: 'read-only' });
    check(h2.getSize() === 10000 && h3.getSize() === 10000, 'two read-only handles at once');
    throws('write on read-only', () => h2.write(a), 'NoModificationAllowedError');
    await rejects('readwrite while read-only ones are open', fh.createSyncAccessHandle(), 'NoModificationAllowedError');
    h2.close(); h3.close();

    // 8 KB pages, one at a time (the PGlite pattern)
    const N = 300, PAGE = 8192;
    const ph = await (await rw.getFileHandle('pages.bin', { create: true })).createSyncAccessHandle();
    const page = new Uint8Array(PAGE);
    let t0 = performance.now();
    for (let i = 0; i < N; i++) { page[0] = i & 255; ph.write(page, { at: ((i * 7919) % N) * PAGE }); }
    const tw = performance.now() - t0;
    t0 = performance.now();
    let bad = 0;
    for (let i = 0; i < N; i++) { ph.read(page, { at: ((i * 7919) % N) * PAGE }); if (page[0] !== (i & 255)) bad++; }
    const tr = performance.now() - t0;
    ph.close();
    check(bad === 0, `8 KB pages, sync handle: ${Math.round(N / tw * 1000)} writes/s, ${Math.round(N / tr * 1000)} reads/s, ${bad} bad`);

    // syncDirectory: blocking ops by path
    const d = files.syncDirectory(rw);
    d.mkdir('/sd/a/b', { recursive: true });
    d.writeFile('sd/a/b/f.txt', 'hi');
    check(new TextDecoder().decode(d.readFile('/sd/a/b/f.txt')) === 'hi', 'mkdir -p, writeFile, readFile');
    check(d.stat('sd/a').kind === 'directory' && d.stat('sd/a/b/f.txt').size === 2, 'stat');
    check(JSON.stringify(d.readdir('sd/a/b')) === '["f.txt"]', 'readdir');
    const o1 = d.open('sd/a/b/f.txt'), o2 = d.open('sd/a/b/f.txt');
    o1.write(new TextEncoder().encode('HI'), { at: 0 });
    const two = new Uint8Array(2); o2.read(two, { at: 0 });
    check(new TextDecoder().decode(two) === 'HI', 'two unsafe opens of one file see each other');
    o1.close(); o2.close();
    d.rename('sd/a/b/f.txt', 'sd/g.txt');
    check(d.stat('sd/g.txt').size === 2, 'rename');
    try { d.stat('sd/a/b/f.txt'); check(false, 'old name gone'); } catch (err) { check(err.name === 'NotFoundError', 'old name: NotFoundError'); }
    d.flush('sd/g.txt');
    d.truncate('sd/g.txt', 1);
    check(d.stat('sd/g.txt').size === 1, 'truncate by path');
    throws('rmdir non-empty', () => d.rmdir('sd'), 'InvalidModificationError');
    d.remove('sd', { recursive: true });
    throws('stat after remove', () => d.stat('sd'), 'NotFoundError');
    throws('a path with ..', () => d.stat('../x'), 'TypeError');

    // install(): the standard names, navigator.storage.getDirectory() → the app folder
    files.install();
    const root = await navigator.storage.getDirectory();
    check(root instanceof FileSystemDirectoryHandle && root.name === 'files', 'install(): navigator.storage.getDirectory() is the app folder');
    const sh = await (await root.getFileHandle('w.bin', { create: true })).createSyncAccessHandle();
    sh.write(new Uint8Array([1, 2, 3]), { at: 0 });
    check(sh.getSize() === 3, 'sync handle on the app folder');
    sh.close();
    await root.removeEntry('w.bin');
  } catch (err) {
    check(false, 'worker threw ' + err?.name + ' ' + err?.message);
  }
  postMessage({ done: true });
};
