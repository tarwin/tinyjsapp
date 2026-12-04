// The official SQLite WASM build, UNMODIFIED, on real files: tiny.files'
// install() gives it the OPFS globals and navigator.storage.getDirectory()
// (the app's folder), and its own opfs-sahpool VFS does the rest.
//   sq1: fresh pool: bulk insert, single-row commits, then the harness
//        SIGKILLs the app (no close, like a crash).
//   sq2: reopen the pool; every committed row must be there.
// Fetch the build first: node test/files/fetch-sqlite.mjs
import { files } from '/__tiny/files.js';
import sqlite3InitModule from './vendor/sqlite/index.mjs';

files.install();
const line = (k, m) => postMessage({ line: [k, m] });
const ms = (t0) => Math.round(performance.now() - t0);

// how many durable syncs SQLite asks for, and what they cost
const fl = { n: 0, ms: 0 };
const origFlush = files.FileSystemSyncAccessHandle.prototype.flush;
files.FileSystemSyncAccessHandle.prototype.flush = function () {
  const t = performance.now();
  origFlush.call(this);
  fl.n++; fl.ms += performance.now() - t;
};
const flushes = () => {
  const r = `${fl.n} flushes, ${(fl.ms / Math.max(fl.n, 1)).toFixed(2)} ms each`;
  fl.n = 0; fl.ms = 0;
  return r;
};
const autocommits = (db, label, n) => {
  const t0 = performance.now();
  const st = db.prepare('INSERT INTO t (v, n) VALUES (?, ?)');
  for (let i = 0; i < n; i++) st.bind([label + '-' + i, -i]).stepReset();
  st.finalize();
  return `${n} single-row autocommit inserts, ${((performance.now() - t0) / n).toFixed(2)} ms each — ${flushes()}`;
};

onmessage = async ({ data: { phase } }) => {
  try {
    let t0 = performance.now();
    const sqlite3 = await sqlite3InitModule({ print: () => {}, printErr: (s) => line('INFO', 'sqlite: ' + s) });
    line('INFO', `sqlite ${sqlite3.version.libVersion}: init ${ms(t0)} ms`);
    // the WebKit-collects-the-wrapper trap: install() must survive init
    line(navigator.storage.getDirectory === files.getDirectory ? 'PASS' : 'FAIL',
      'navigator.storage.getDirectory is still tiny.files\' after init');
    t0 = performance.now();
    const pool = await sqlite3.installOpfsSAHPoolVfs({ directory: 'sqlite-test', clearOnInit: phase === 'sq1' });
    line('INFO', `opfs-sahpool: install ${ms(t0)} ms, capacity ${pool.getCapacity()}`);
    const root = await files.getDirectory();
    line((await root.list()).some((e) => e.name === 'sqlite-test') ? 'PASS' : 'FAIL',
      'the pool is in the app folder (tiny.files), not WebKit\'s own OPFS');
    const db = new pool.OpfsSAHPoolDb('/t.db');
    const count = () => db.selectValue('SELECT count(*) FROM t');
    if (phase === 'sq1') {
      line('INFO', `journal_mode ${db.selectValue('PRAGMA journal_mode')}, synchronous ${db.selectValue('PRAGMA synchronous')}`);
      db.exec('CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, n INT)');
      flushes();
      t0 = performance.now();
      db.exec(`WITH RECURSIVE g(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM g WHERE x < 10000)
               INSERT INTO t (v, n) SELECT hex(randomblob(16)), x FROM g`);
      line('INFO', `10,000-row insert (one transaction) ${ms(t0)} ms — ${flushes()}`);
      line('INFO', 'synchronous=FULL: ' + autocommits(db, 'full', 200));
      db.exec('PRAGMA synchronous=NORMAL');
      line('INFO', 'synchronous=NORMAL: ' + autocommits(db, 'normal', 100));
      db.exec('PRAGMA synchronous=FULL');
      t0 = performance.now();
      const q = db.prepare('SELECT v FROM t WHERE id = ?');
      for (let i = 0; i < 200; i++) { q.bind([1 + ((i * 7919) % 10000)]).step(); q.reset(); }
      q.finalize();
      line('INFO', `200 indexed lookups, ${((performance.now() - t0) / 200).toFixed(3)} ms each`);
      const n = count();
      line(n === 10300 ? 'PASS' : 'FAIL', `sqlite: ${n} rows before the kill (want 10300)`);
      line('KILLME', 'sq1 done; kill the app now, without closing the database');
    } else {
      const n = count();
      line(n === 10300 ? 'PASS' : 'FAIL', `sqlite: reopened after the kill, ${n} rows (want 10300)`);
      const ok = db.selectValue('PRAGMA integrity_check');
      line(ok === 'ok' ? 'PASS' : 'FAIL', `integrity_check: ${ok}`);
      db.close();
      postMessage({ end: true });
    }
  } catch (e) {
    line('FAIL', `sqlite worker: ${e?.name}: ${e?.message} ${e?.stack || ''}`);
    postMessage({ end: true });
  }
};
