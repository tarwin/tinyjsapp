// tiny.files self-driving test (macOS first; same page on every OS).
// Phases (TINYJS_FILES_PHASE): main (everything that needs no human),
// perm-ok / perm-cancel (run with TINYJS_TEST_AUTODLG=ok|cancel: the
// confirm behind requestPermission, the save picker's cancel).
const logEl = document.getElementById('log');
const line = (k, m) => { logEl.textContent += k + ' ' + m + '\n'; tiny.api.call('line', [k, m]).catch(() => {}); };
const check = (ok, m) => line(ok ? 'PASS' : 'FAIL', m);
const info = (m) => line('INFO', m);
const call = (m, p) => tiny.api.call(m, p);
const ms = (t0) => (performance.now() - t0).toFixed(1);
const step = async (label, fn, sec = 30) => {
  line('STEP', label);
  let to;
  try {
    await Promise.race([fn(), new Promise((_, rej) => { to = setTimeout(() => rej(new Error('timed out after ' + sec + 's')), sec * 1000); })]);
  } catch (e) { check(false, label + ': threw ' + (e?.name || '') + ' ' + (e?.message ?? String(e))); }
  finally { clearTimeout(to); }
};
// expect a rejection with this DOMException/Error name
const rejects = async (label, p, name) => {
  try { await p; check(false, `${label}: resolved, wanted ${name}`); }
  catch (e) { check(e?.name === name, `${label}: ${e?.name} (${e?.message})${e?.errno ? ' errno ' + e.errno : ''}`); }
};
function fill(n, seed) {
  const u8 = new Uint8Array(n);
  const u32 = new Uint32Array(u8.buffer, 0, n >> 2);
  let x = seed | 1;
  for (let i = 0; i < u32.length; i++) { x ^= x << 13; x ^= x >>> 17; x ^= x << 5; u32[i] = x; }
  return u8;
}
async function sha(u8) {
  const h = new Uint8Array(await crypto.subtle.digest('SHA-256', u8));
  return Array.from(h.slice(0, 8), (x) => x.toString(16).padStart(2, '0')).join('');
}

await new Promise((r) => (window.tiny ? r() : addEventListener('load', r)));
const F = tiny.files;
const S = await call('setup');
info(`phase ${S.phase}, scratch ${S.root}`);

if (S.phase === 'pg1' || S.phase === 'pg2') {
  const rwDir = await F.fromGrant(S.rw);
  const wk = new Worker('/pg-worker.js', { type: 'module' });
  await new Promise((res) => {
    wk.onmessage = (e) => { if (e.data.line) line(...e.data.line); if (e.data.end) res(); };
    wk.onerror = (e) => { line('FAIL', 'pg worker: ' + (e.message || 'load failed')); res(); };
    const m = F.forWorker(rwDir);
    wk.postMessage({ phase: S.phase, dir: m, durable: S.durable, debug: S.debug }, m.transfer);
  });
  await call('report');
  throw new Error('end of phase');
}

if (S.phase === 'sq1' || S.phase === 'sq2') {
  // the Worker only uses navigator.storage.getDirectory(), but a
  // forWorker() message is what carries Windows' fast path for sync calls
  const m = F.forWorker(await F.getDirectory());
  const wk = new Worker('/sqlite-worker.js', { type: 'module' });
  await new Promise((res) => {
    wk.onmessage = (e) => { if (e.data.line) line(...e.data.line); if (e.data.end) res(); };
    wk.onerror = (e) => { line('FAIL', 'sqlite worker: ' + (e.message || 'load failed')); res(); };
    wk.postMessage({ phase: S.phase, app: m }, m.transfer);
  });
  await call('report');
  throw new Error('end of phase');
}

if (S.phase === 'perm-ok' || S.phase === 'perm-cancel') {
  const ro = await F.fromGrant(S.ro);
  await step('queryPermission on a read grant', async () => {
    check(await ro.queryPermission({ mode: 'read' }) === 'granted', 'read: granted');
    check(await ro.queryPermission({ mode: 'readwrite' }) === 'prompt', 'readwrite: prompt');
  });
  if (S.phase === 'perm-ok') {
    await step('requestPermission readwrite (auto-OK)', async () => {
      check(await ro.requestPermission({ mode: 'readwrite' }) === 'granted', 'the confirm said yes: granted');
      const f = await ro.getFileHandle('made-after-ok.txt', { create: true });
      const w = await f.createWritable();
      await w.write('ok');
      await w.close();
      check(await call('readText', { path: 'scratch/ro/made-after-ok.txt' }) === 'ok', 'wrote through the upgraded grant');
    });
  } else {
    await step('requestPermission readwrite (auto-cancel)', async () => {
      check(await ro.requestPermission({ mode: 'readwrite' }) === 'denied', 'the confirm said no: denied');
      await rejects('createWritable on the read grant (asks, cancelled)', ro.getFileHandle('readme.txt').then((f) => f.createWritable()), 'NotAllowedError');
    });
    await step('showSaveFilePicker cancelled', async () => {
      await rejects('showSaveFilePicker', F.showSaveFilePicker({ suggestedName: 'x.txt' }), 'AbortError');
    });
  }
  await call('report');
  throw new Error('end of phase');
}

// ---- hand: the native pickers and a drop, with a person clicking ------------
// FILES_TEST_PHASE=hand. Each step says in the window what to pick.
if (S.phase === 'hand' || S.phase === 'hand1') {
  const say = document.createElement('div');
  say.style.cssText = 'font: 600 20px system-ui; padding: 14px; margin: 8px 0; background: #ffe9a8; border-radius: 8px';
  logEl.before(say);
  const ask = async (text) => { say.textContent = text; info('ASK ' + text); await new Promise((r) => setTimeout(r, 1500)); };
  const T = 180;
  if (S.phase === 'hand1') await step('tiny.dialog.openFiles() for comparison', async () => {
    await ask('A — plain tiny.dialog.openFiles(): try to ⌘-click TWO OR MORE files, then Open.');
    const ps = await tiny.dialog.openFiles();
    info(`tiny.dialog.openFiles() returned ${JSON.stringify(ps)}`);
  }, T);
  await step('showOpenFilePicker({ multiple: true })', async () => {
    await ask('1/5 — Open panel: pick TWO OR MORE files (⌘-click), then Open.');
    const hs = await F.showOpenFilePicker({ multiple: true });
    check(Array.isArray(hs) && hs.length >= 2 && hs.every((h) => h instanceof F.FileSystemFileHandle), `got ${hs.length} file handles: ${hs.map((h) => h.name).join(', ')}`);
    const f = await hs[0].getFile();
    check(f instanceof File && f.name === hs[0].name, `getFile(): ${f.name} ${f.size} bytes`);
    check(await hs[0].queryPermission({ mode: 'read' }) === 'granted' && await hs[0].queryPermission({ mode: 'readwrite' }) === 'prompt', 'read granted, readwrite prompt (mode defaults to read)');
  }, T);
  if (S.phase === 'hand1') { say.textContent = 'Done. You can close this window.'; await call('report'); throw new Error('end of phase'); }
  await step('showOpenFilePicker({ types: .txt })', async () => {
    await ask('2/5 — Open panel: only .txt files should be pickable. Pick one .txt file.');
    const [h] = await F.showOpenFilePicker({ types: [{ description: 'Text', accept: { 'text/plain': ['.txt'] } }] });
    check(h.name.endsWith('.txt'), `picked ${h.name}`);
    info(`its text starts: ${JSON.stringify((await (await h.getFile()).text()).slice(0, 40))}`);
  }, T);
  await step('showSaveFilePicker({ suggestedName })', async () => {
    await ask('3/5 — Save panel: keep the name "saved-by-picker.txt", save it in the "pick" folder, then Save.');
    const h = await F.showSaveFilePicker({ suggestedName: 'saved-by-picker.txt', types: [{ accept: { 'text/plain': ['.txt'] } }] });
    check(h instanceof F.FileSystemFileHandle, `save handle: ${h.name}`);
    check(await h.queryPermission({ mode: 'readwrite' }) === 'granted', 'readwrite granted without asking again');
    const w = await h.createWritable();
    await w.write('written through showSaveFilePicker ' + new Date().toISOString());
    await w.close();
    check((await (await h.getFile()).text()).startsWith('written through showSaveFilePicker'), 'wrote it and read it back');
  }, T);
  await step('showDirectoryPicker({ mode: readwrite })', async () => {
    await ask('4/5 — Folder panel: pick the "pick" folder, then Open.');
    const d = await F.showDirectoryPicker({ mode: 'readwrite' });
    check(d instanceof F.FileSystemDirectoryHandle, `directory: ${d.name}`);
    const names = []; for await (const [n] of d) names.push(n);
    check(names.length > 0, `lists ${names.length} entries: ${names.sort().join(', ')}`);
    check(await d.queryPermission({ mode: 'readwrite' }) === 'granted', 'readwrite granted');
    const f = await d.getFileHandle('made-in-picked-folder.txt', { create: true });
    const w = await f.createWritable(); await w.write('hi'); await w.close();
    check((await (await f.getFile()).text()) === 'hi', 'created a file in it');
    await d.removeEntry('made-in-picked-folder.txt');
    names.length = 0; for await (const [n] of d) names.push(n);
    check(!names.includes('made-in-picked-folder.txt'), 'and removed it again');
  }, T);
  await step('a dropped file through fromDrop', async () => {
    await ask('5/5 — Drag a file from Finder (any file in "pick") and drop it on this window.');
    const paths = await new Promise((res) => { const off = tiny.win.onDrop((p) => { off(); res(p); }); });
    check(Array.isArray(paths) && paths.length > 0, `dropped: ${paths.map((p) => p.split('/').pop()).join(', ')}`);
    const h = await F.fromDrop(paths[0]);
    const f = await h.getFile();
    check(h instanceof F.FileSystemFileHandle && f.size >= 0, `fromDrop: ${h.name}, ${f.size} bytes`);
    check(await h.queryPermission({ mode: 'readwrite' }) === 'prompt', 'read only by default (readwrite: prompt)');
    await rejects('fromDrop(a sibling nobody dropped)', F.fromDrop(paths[0].replace(/[^/]+$/, 'not-dropped.txt')), 'NotAllowedError');
  }, T);
  say.textContent = 'Done. You can close this window.';
  await call('report');
  throw new Error('end of phase');
}

// ---- reload: grants die with the document ---------------------------------
const old = sessionStorage.getItem('oldToken');
if (old) {
  sessionStorage.removeItem('oldToken');
  await step('a grant from before the reload is dead', async () => {
    await rejects('fromGrant(old token)', F.fromGrant(old), 'NotAllowedError');
    const r = await fetch('/__tiny/files/list?p=', { method: 'POST', headers: { 'X-Tiny-Files': old } });
    check((await r.json()).err === 'EREVOKED', 'raw request with the old token: EREVOKED');
  });
  await call('report');
  throw new Error('end (after the reload)');
}

const app = await F.getDirectory();
const rw = await F.fromGrant(S.rw);
const ro = await F.fromGrant(S.ro);
const one = await F.fromGrant(S.one);

await step('handles from every source', async () => {
  check(app.kind === 'directory' && app.name === 'files', `getDirectory(): ${app.kind} "${app.name}"`);
  check(app === await F.getDirectory() || (await app.isSameEntry(await F.getDirectory())), 'getDirectory() again: the same folder');
  check(rw.kind === 'directory' && rw.name === 'scratch', `fromGrant(rw): ${rw.kind} ${rw.name}`);
  check(one.kind === 'file' && one.name === 'one.txt', `fromGrant(file): ${one.kind} ${one.name}`);
  check(rw instanceof F.FileSystemDirectoryHandle && one instanceof F.FileSystemFileHandle, 'instanceof the classes');
  check(await rw.queryPermission({ mode: 'readwrite' }) === 'granted', 'rw grant: readwrite granted');
});

await step('create, write, read back', async () => {
  const d = await rw.getDirectoryHandle('t', { create: true });
  const f = await d.getFileHandle('a.txt', { create: true });
  const w = await f.createWritable();
  await w.write('hello ');
  await w.write(new TextEncoder().encode('world'));
  await w.write(new Blob(['!'])); // a Blob: the client must send bytes
  await w.close();
  check(await (await f.getFile()).text() === 'hello world!', 'getFile().text()');
  check(await call('readText', { path: 'scratch/t/a.txt' }) === 'hello world!', 'on disk (read by the backend)');
  const file = await f.getFile();
  check(file instanceof File && file.name === 'a.txt' && file.size === 12 && file.type === 'text/plain', `a real File: ${file.name} ${file.size} ${file.type}`);
  check(Math.abs(file.lastModified - Date.now()) < 60e3, 'lastModified is now-ish');
});

await step('writable: keepExistingData, seek, truncate, atomic close, abort', async () => {
  const f = await rw.getDirectoryHandle('t').then((d) => d.getFileHandle('a.txt'));
  let w = await f.createWritable({ keepExistingData: true });
  await w.seek(6);
  await w.write('WORLD');
  check(await call('readText', { path: 'scratch/t/a.txt' }) === 'hello world!', 'before close the original is untouched');
  await w.close();
  check(await (await f.getFile()).text() === 'hello WORLD!', 'after close: keep + seek + write');
  w = await f.createWritable({ keepExistingData: true });
  await w.truncate(5);
  await w.write({ type: 'write', position: 5, data: '?' });
  await w.close();
  check(await (await f.getFile()).text() === 'hello?', 'truncate + positioned write');
  w = await f.createWritable();
  await w.write('discard me');
  await w.abort();
  check(await (await f.getFile()).text() === 'hello?', 'abort leaves the file as it was');
  const left = (await rw.list({ recursive: true })).filter((e) => e.name.endsWith('.crswap'));
  check(left.length === 0, `no swap files left behind (${left.map((e) => e.path).join(', ') || 'none'})`);
});

await step('pipeTo a writable (a download)', async () => {
  const data = fill(3 << 20, 7);
  const f = await rw.getFileHandle('piped.bin', { create: true });
  await new Response(new Blob([data])).body.pipeTo(await f.createWritable());
  const d = await call('digest', { path: 'scratch/piped.bin' });
  check(d.size === data.length && d.sha === await sha(data), `piped 3 MB, digest ${d.sha}`);
});

await step('directories: entries, list, resolve, remove', async () => {
  const d = await rw.getDirectoryHandle('t');
  await d.getDirectoryHandle('sub', { create: true }).then((s) => s.getFileHandle('deep.txt', { create: true }));
  const names = [];
  for await (const [n, h] of d) names.push(n + ':' + h.kind);
  check(names.sort().join(',') === 'a.txt:file,sub:directory', `for await: ${names.join(',')}`);
  const keys = []; for await (const k of d.keys()) keys.push(k);
  check(keys.length === 2, 'keys()');
  const L = await rw.list({ stat: true, recursive: true });
  const deep = L.find((e) => e.path === 't/sub/deep.txt');
  check(!!deep && deep.kind === 'file' && deep.size === 0 && deep.lastModified > 0, 'list({stat, recursive}) has t/sub/deep.txt with a size and time');
  check(!L.some((e) => e.path === 'up' || e.path === 'outside-link.txt'), 'list hides symlinks');
  const sub = await d.getDirectoryHandle('sub');
  const deepH = await sub.getFileHandle('deep.txt');
  const path = await rw.resolve(deepH);
  check(JSON.stringify(path) === '["t","sub","deep.txt"]', `resolve: ${JSON.stringify(path)}`);
  check(await deepH.isSameEntry(await (await (await rw.getDirectoryHandle('t')).getDirectoryHandle('sub')).getFileHandle('deep.txt')), 'isSameEntry');
  await rejects('removeEntry(non-empty dir)', d.removeEntry('sub'), 'InvalidModificationError');
  await d.removeEntry('sub', { recursive: true });
  check(!(await call('exists', { path: 'scratch/t/sub' })), 'removeEntry recursive: gone');
});

await step('errors the spec names', async () => {
  await rejects('getFileHandle(missing)', rw.getFileHandle('nope.txt'), 'NotFoundError');
  await rejects('getFileHandle(a directory)', rw.getFileHandle('t'), 'TypeMismatchError');
  await rejects('getDirectoryHandle(a file)', rw.getDirectoryHandle('one.txt'), 'TypeMismatchError');
  await rejects('name ".."', rw.getFileHandle('..'), 'TypeError');
  await rejects('name with a slash', rw.getFileHandle('a/b'), 'TypeError');
  await rejects('createSyncAccessHandle on the main thread', one.createSyncAccessHandle(), 'InvalidStateError');
  await rejects('fromDrop(a path nobody dropped)', F.fromDrop('/etc/hosts'), 'NotAllowedError');
});

await step('symlinks never lead out', async () => {
  await rejects('getDirectoryHandle(link to a parent)', rw.getDirectoryHandle('up'), 'NotAllowedError');
  if (S.links?.file === false) info('no file symlink (Windows without Developer Mode): that check skipped');
  else await rejects('getFileHandle(link to a file outside)', rw.getFileHandle('outside-link.txt'), 'NotAllowedError');
  // a link swapped in AFTER the page holds a handle into that folder
  const sw = await rw.getDirectoryHandle('swap', { create: true });
  const inner = await sw.getFileHandle('inner.txt', { create: true });
  check(await call('outside', { op: 'swaplink', path: 'scratch/swap' }), 'scratch/swap replaced by a link out of the grant');
  await rejects('a handle under a folder swapped for a link', inner.getFile(), 'NotAllowedError');
  await rejects('getFileHandle through the swapped folder', sw.getFileHandle('outside.txt'), 'NotAllowedError');
  // Windows names: an NTFS alternate data stream, DOS devices (elsewhere: just missing files)
  for (const p of ['../outside.txt', 'up/outside.txt', 'up', '/etc/hosts', 'a/../../outside.txt',
    'one.txt::$DATA', 'one.txt:x', 'CON', 'nul.txt', 'swap/outside.txt']) {
    const r = await fetch('/__tiny/files/read?p=' + encodeURIComponent(p), { headers: { 'X-Tiny-Files': S.rw } });
    const ct = r.headers.get('content-type');
    const body = ct?.startsWith('application/json') ? await r.json() : null;
    check(!!body?.err, `raw read of ${JSON.stringify(p)}: ${body?.err ?? 'GOT BYTES'}`);
  }
});

await step('read-only grant', async () => {
  const f = await ro.getFileHandle('readme.txt');
  check(await (await f.getFile()).text() === 'read only\n', 'reads');
  const r = await fetch('/__tiny/files/get?p=x.txt&kind=file&create=1', { method: 'POST', headers: { 'X-Tiny-Files': S.ro } });
  check((await r.json()).err === 'EROFS', 'raw create on a read grant: EROFS');
  const r2 = await fetch('/__tiny/files/open?p=readme.txt&mode=writable', { method: 'POST', headers: { 'X-Tiny-Files': S.ro } });
  check((await r2.json()).err === 'EROFS', 'raw writable open on a read grant: EROFS');
});

await step('forged and missing tokens', async () => {
  const r = await fetch('/__tiny/files/list?p=', { method: 'POST', headers: { 'X-Tiny-Files': '0123456789abcdef0123456789abcdef' } });
  check((await r.json()).err === 'EREVOKED', 'a guessed token: EREVOKED');
  const r2 = await fetch('/__tiny/files/write?f=x', { method: 'PUT', body: new Uint8Array(4) });
  check(r2.status === 403, `no token header: ${r2.status}`);
  const r3 = await fetch('/__tiny/files/read?p=one.txt', { headers: { 'X-Tiny-Files': S.rw, Accept: 'text/html' } });
  check(r3.status === 403, `asked for as a document: ${r3.status}`);
});

await step('a hostile page: line injection through files.upgrade', async () => {
  // a tab after a real token once turned the dry-run upgrade into a
  // commit (read → readwrite, no dialog); a newline added a command
  const tab = await call('files.upgrade', { t: S.ro + '\t1' });
  check(tab === false, `token + "\\t1": refused (${tab})`);
  const nl = await call('files.upgrade', { t: S.ro + '\t0\nFGRANT 1 main\tany\trw\t0\t' + S.root });
  check(nl === false, `token + newline + FGRANT: refused (${nl})`);
  const odd = await call('files.upgrade', { t: { toString: () => S.ro } });
  check(odd === false, `a non-string token: refused (${odd})`);
  check(await ro.queryPermission({ mode: 'readwrite' }) === 'prompt', 'the read grant is still read-only');
  const r = await fetch('/__tiny/files/get?p=x.txt&kind=file&create=1', { method: 'POST', headers: { 'X-Tiny-Files': S.ro } });
  check((await r.json()).err === 'EROFS', 'and still refuses a write: EROFS');
});

await step('a file grant: just that file', async () => {
  check(await (await one.getFile()).text() === 'one file\n', 'reads');
  const r = await fetch('/__tiny/files/read?p=../outside.txt', { headers: { 'X-Tiny-Files': S.one } });
  check(!!(await r.json()).err, 'a path under a file grant: refused');
  await rejects('move(name) onto a sibling the grant does not cover', one.move('sibling.txt'), 'InvalidModificationError');
  check(await call('readText', { path: 'scratch/sibling.txt' }) === 'sibling\n', 'the sibling is untouched');
  await one.move('one-renamed.txt');
  check(one.name === 'one-renamed.txt' && await call('exists', { path: 'scratch/one-renamed.txt' }), 'move(name) renames it');
  check(await (await one.getFile()).text() === 'one file\n', 'still readable after the rename');
});

await step('move within a grant', async () => {
  const d = await rw.getDirectoryHandle('t');
  const f = await d.getFileHandle('a.txt');
  await f.move(rw, 'moved.txt');
  check(f.name === 'moved.txt' && await call('exists', { path: 'scratch/moved.txt' }), 'move(dir, name)');
  check(JSON.stringify(await rw.resolve(f)) === '["moved.txt"]', 'the handle follows the file');
});

await step('lazy getFile and url()', async () => {
  const data = fill(5 << 20, 3);
  const f = await rw.getFileHandle('big.bin', { create: true });
  const w = await f.createWritable();
  await w.write(data);
  await w.close();
  const lazy = await f.getFile({ lazy: true });
  check(lazy.size === data.length && !(lazy instanceof Blob), `lazy: size ${lazy.size}, not a Blob`);
  const part = new Uint8Array(await lazy.slice(1000, 1100).arrayBuffer());
  check(part.length === 100 && part.every((b, i) => b === data[1000 + i]), 'slice(1000, 1100) reads just that');
  const tail = new Uint8Array(await lazy.slice(-10).arrayBuffer());
  check(tail.every((b, i) => b === data[data.length - 10 + i]), 'slice(-10)');
  let n = 0; for await (const c of lazy.stream()) n += c.length;
  check(n === data.length, `stream() read ${n} bytes`);
  const u = await f.url();
  check(u.startsWith('app://localhost/__tiny/files/u/'), 'url(): ' + u.replace(/u\/[0-9a-f]+/, 'u/…'));
  const r = await fetch(u, { headers: { Range: 'bytes=10-19' } });
  const b = new Uint8Array(await r.arrayBuffer());
  check(r.status === 206 && b.length === 10 && b.every((x, i) => x === data[10 + i]), `Range on url(): ${r.status} ${b.length} bytes`);
  const r2 = await fetch(u.replace(/u\/[0-9a-f]+/, 'u/' + '0'.repeat(32)));
  check(r2.status === 403, `a guessed url token: ${r2.status}`);
});

await step('big files (eager)', async () => {
  const data = fill(50 << 20, 11);
  const f = await app.getFileHandle('fifty.bin', { create: true });
  let t0 = performance.now();
  const w = await f.createWritable();
  await w.write(data);
  await w.close();
  const tw = ms(t0);
  t0 = performance.now();
  const back = new Uint8Array(await (await f.getFile()).arrayBuffer());
  const tr = ms(t0);
  check(back.length === data.length && await sha(back) === await sha(data), `50 MB: write ${tw} ms, read ${tr} ms`);
  await app.removeEntry('fifty.bin');
});

await step('FileSystemObserver: changes made outside the page', async () => {
  const d = await rw.getDirectoryHandle('watched', { create: true });
  // links out of the watched tree, one made before observe() and one after:
  // a recursive watch never follows either (Linux: O_NOFOLLOW openat chain)
  await call('outside', { op: 'mkdir', path: 'escdir' });
  const linked = await call('outside', { op: 'link', path: 'scratch/watched/esc1', to: 'escdir' });
  const got = [];
  const obs = new F.FileSystemObserver((recs) => { for (const r of recs) got.push(r); });
  await obs.observe(d, { recursive: true });
  const waitFor = async (pred, what) => {
    for (let i = 0; i < 60 && !got.some(pred); i++) await new Promise((r) => setTimeout(r, 50));
    const r = got.find(pred);
    check(!!r, `${what}${r ? '' : ' (got: ' + got.map((x) => x.type + ' ' + x.relativePathComponents.join('/')).join(', ') + ')'}`);
    return r;
  };
  const rel = (r) => r.relativePathComponents.join('/');
  await call('outside', { op: 'write', path: 'scratch/watched/n.txt', text: 'x' });
  const ap = await waitFor((r) => r.type === 'appeared' && rel(r) === 'n.txt', 'a new file: appeared n.txt');
  check(ap && ap.root === d && ap.changedHandle.kind === 'file' && ap.changedHandle.name === 'n.txt', 'root and changedHandle');
  await call('outside', { op: 'write', path: 'scratch/watched/n.txt', text: 'xy' });
  await waitFor((r) => r.type === 'modified' && rel(r) === 'n.txt', 'rewritten: modified n.txt');
  await call('outside', { op: 'mkdir', path: 'scratch/watched/sub' });
  await call('outside', { op: 'write', path: 'scratch/watched/sub/deep.txt', text: 'd' });
  await waitFor((r) => r.type === 'appeared' && rel(r) === 'sub/deep.txt', 'recursive: appeared sub/deep.txt');
  await call('outside', { op: 'rename', path: 'scratch/watched/n.txt', to: 'scratch/watched/m.txt' });
  await waitFor((r) => (r.type === 'moved' && rel(r) === 'm.txt' && r.relativePathMovedFrom?.join('/') === 'n.txt')
    || (r.type === 'appeared' && rel(r) === 'm.txt'), 'renamed: moved n.txt → m.txt');
  await call('outside', { op: 'remove', path: 'scratch/watched/m.txt' });
  await waitFor((r) => r.type === 'disappeared' && rel(r) === 'm.txt', 'deleted: disappeared m.txt');
  if (linked) {
    await call('outside', { op: 'link', path: 'scratch/watched/esc2', to: 'escdir' });
    await new Promise((r) => setTimeout(r, 300));
    const n0 = got.length;
    await call('outside', { op: 'write', path: 'escdir/leak.txt', text: 'l' });
    await new Promise((r) => setTimeout(r, 500));
    const leaked = got.slice(n0).filter((r) => rel(r).includes('leak'));
    check(!leaked.length, `links out of the tree are not followed (${leaked.map(rel).join(', ') || 'no records'})`);
  } else info('no symlink privilege: link-follow check skipped');
  // a file watch
  const fh = await d.getFileHandle('solo.txt', { create: true });
  const fgot = [];
  const fobs = new F.FileSystemObserver((recs) => fgot.push(...recs));
  await fobs.observe(fh);
  await call('outside', { op: 'write', path: 'scratch/watched/other.txt', text: 'o' });
  await call('outside', { op: 'write', path: 'scratch/watched/solo.txt', text: 's' });
  for (let i = 0; i < 60 && !fgot.length; i++) await new Promise((r) => setTimeout(r, 50));
  await new Promise((r) => setTimeout(r, 300));
  check(fgot.length > 0 && fgot.every((r) => r.changedHandle === fh && r.relativePathComponents.length === 0),
    `a file watch sees only that file (${fgot.map((r) => r.type).join(', ') || 'nothing'})`);
  obs.disconnect(); fobs.disconnect();
  const before = got.length;
  await call('outside', { op: 'write', path: 'scratch/watched/after.txt', text: 'a' });
  await new Promise((r) => setTimeout(r, 400));
  check(got.length === before, 'after disconnect(): no more records');
});

await step('worker: sync handles, locks, syncDirectory', async () => {
  const wk = new Worker('/worker.js', { type: 'module' });
  const done = new Promise((res, rej) => {
    wk.onmessage = (e) => { if (e.data.line) line(...e.data.line); if (e.data.done) res(); };
    wk.onerror = (e) => rej(new Error('worker error: ' + (e.message || 'load failed')));
  });
  const m = F.forWorker(rw);
  wk.postMessage({ rw: m }, m.transfer);
  await done;
  wk.terminate();
}, 90);

sessionStorage.setItem('oldToken', S.rw);
info('reloading to check the grants die with the page');
location.reload();
