// PGlite in a Worker on TinyFS (tinyfs.js), on a folder the page granted.
//   pg1: fresh database: create, bulk insert, single-row commits, then the
//        harness SIGKILLs the app (no close, like a crash).
//   pg2: reopen the same folder; every committed row must be there.
import { PGlite } from './vendor/pglite/index.js';
import { files } from '/__tiny/files.js';
import { TinyFS } from './tinyfs.js';

const line = (k, m) => postMessage({ line: [k, m] });
// PGlite says why it failed on the console: keep the last lines for a FAIL
const tail = [];
for (const k of ['log', 'warn', 'error', 'info']) {
  const orig = console[k];
  console[k] = (...a) => { tail.push(a.map((x) => (typeof x === 'string' ? x : JSON.stringify(x))).join(' ')); if (tail.length > 40) tail.shift(); orig.apply(console, a); };
}
const ms = (t0) => Math.round(performance.now() - t0);
const fsStats = (fs) => `${fs.stats.calls} calls (reads ${fs.stats.reads}, writes ${fs.stats.writes}, meta ${fs.stats.meta}, fsync ${fs.stats.fsyncs}), ${(fs.stats.writeBytes / 1048576).toFixed(1)} MB written`;
const reset = (fs) => { for (const k in fs.stats) fs.stats[k] = 0; };

async function workload(db, label, fs) {
  let t0 = performance.now();
  await db.exec('CREATE TABLE IF NOT EXISTS t (id serial PRIMARY KEY, v text, n int)');
  await db.exec(`INSERT INTO t (v, n) SELECT md5(g::text), g FROM generate_series(1, 10000) g`);
  line('INFO', `${label}: create table + 10,000-row insert ${ms(t0)} ms${fs ? ' — ' + fsStats(fs) : ''}`);
  if (fs) reset(fs);
  t0 = performance.now();
  for (let i = 0; i < 200; i++) await db.query('INSERT INTO t (v, n) VALUES ($1, $2)', ['one-' + i, -i]);
  line('INFO', `${label}: 200 single-row autocommit inserts, ${((performance.now() - t0) / 200).toFixed(2)} ms each${fs ? ' — ' + fsStats(fs) : ''}`);
  if (fs) reset(fs);
  t0 = performance.now();
  for (let i = 0; i < 200; i++) await db.query('SELECT v FROM t WHERE id = $1', [1 + ((i * 7919) % 10000)]);
  line('INFO', `${label}: 200 indexed lookups, ${((performance.now() - t0) / 200).toFixed(2)} ms each${fs ? ' — ' + fsStats(fs) : ''}`);
  return (await db.query('SELECT count(*)::int AS n FROM t')).rows[0].n;
}

onmessage = async ({ data: { phase, dir, durable = 'wal', debug } }) => {
  globalThis.DEBUG_FS = debug;
  try {
    const root = files.fromMessage(dir);
    const dbDir = await root.getDirectoryHandle('db', { create: true });
    if (phase === 'pg1') {
      let t0 = performance.now();
      const mem = await PGlite.create();
      line('INFO', `memory: open (initdb) ${ms(t0)} ms`);
      await workload(mem, 'memory');
      await mem.close();

      const fs = new TinyFS(dbDir, { durable, debug: !!globalThis.DEBUG_FS });
      t0 = performance.now();
      const db = await PGlite.create({ fs });
      line('INFO', `disk: open on an empty folder (initdb) ${ms(t0)} ms — ${fsStats(fs)}`);
      reset(fs);
      const n = await workload(db, `disk (${durable})`, fs);
      line(n === 10200 ? 'PASS' : 'FAIL', `disk: ${n} rows before the kill (want 10200)`);
      line('KILLME', 'pg1 done; kill the app now, without closing the database');
    } else {
      const fs = new TinyFS(dbDir, { durable });
      const t0 = performance.now();
      const db = await PGlite.create({ fs });
      line('INFO', `disk: reopen after the kill ${ms(t0)} ms — ${fsStats(fs)}`);
      const r = (await db.query(`SELECT count(*)::int AS n, max(v) FILTER (WHERE v LIKE 'one-%') AS last FROM t`)).rows[0];
      line(r.n === 10200 ? 'PASS' : 'FAIL', `disk: ${r.n} rows after reopen (want 10200), last single insert ${r.last}`);
      await db.query('INSERT INTO t (v, n) VALUES ($1, $2)', ['after-reopen', 0]);
      await db.close();
      line('PASS', 'disk: insert after reopen + clean close');
    }
  } catch (e) {
    line('FAIL', `${phase}: ${e?.name ?? ''} ${e?.message ?? e}`);
    for (const t of tail) line('INFO', 'console: ' + t.slice(0, 300));
  }
  postMessage({ end: true });
};
