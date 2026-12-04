// SPIKE(file-handles) step 3: PGlite in a Worker on TinyFS (real files on disk).
//   pg1: fresh database: create, bulk insert, single-row commits, then the
//        harness SIGKILLs the app — no close, like a crash.
//   pg2: reopen the same folder, check every committed row is there.
import { PGlite } from './vendor/pglite/index.js';
import { TinyFS } from './tinyfs.js';

const line = (k, m) => self.postMessage({ line: [k, m] });
const ms = (t0) => Math.round(performance.now() - t0);
const fsStats = (fs) => `xhr ${fs.stats.xhr} (reads ${fs.stats.reads}, writes ${fs.stats.writes}, meta ${fs.stats.meta}, fsync ${fs.stats.fsyncs}), ${(fs.stats.writeBytes / 1048576).toFixed(1)} MB written`;
const reset = (fs) => { for (const k in fs.stats) fs.stats[k] = 0; };

async function workload(db, label, fs) {
  let t0 = performance.now();
  await db.exec('CREATE TABLE IF NOT EXISTS t (id serial PRIMARY KEY, v text, n int)');
  await db.exec(`INSERT INTO t (v, n) SELECT md5(g::text), g FROM generate_series(1, 10000) g`);
  line('INFO', `${label}: create table + 10,000-row insert ${ms(t0)} ms${fs ? ' — ' + fsStats(fs) : ''}`);
  if (fs) reset(fs);
  t0 = performance.now();
  for (let i = 0; i < 200; i++) await db.query('INSERT INTO t (v, n) VALUES ($1, $2)', ['one-' + i, -i]);
  const each = (performance.now() - t0) / 200;
  line('INFO', `${label}: 200 single-row autocommit inserts, ${each.toFixed(2)} ms each${fs ? ' — ' + fsStats(fs) : ''}`);
  if (fs) reset(fs);
  t0 = performance.now();
  for (let i = 0; i < 200; i++) await db.query('SELECT v FROM t WHERE id = $1', [1 + ((i * 7919) % 10000)]);
  line('INFO', `${label}: 200 indexed lookups, ${((performance.now() - t0) / 200).toFixed(2)} ms each${fs ? ' — ' + fsStats(fs) : ''}`);
  const n = (await db.query('SELECT count(*)::int AS n FROM t')).rows[0].n;
  return n;
}

self.onmessage = async ({ data: { phase, durable, sb } }) => {
  try {
    if (phase === 'pg1') {
      // baseline: same workload, in memory
      let t0 = performance.now();
      const mem = await PGlite.create();
      line('INFO', `memory: open (initdb) ${ms(t0)} ms`);
      await workload(mem, 'memory');
      await mem.close();

      const fs = new TinyFS('db', { durable, sb });
      t0 = performance.now();
      const db = await PGlite.create({ fs });
      line('INFO', `disk: open on an empty folder (initdb) ${ms(t0)} ms — ${fsStats(fs)}`);
      reset(fs);
      const n = await workload(db, `disk (${durable})`, fs);
      line(n === 10200 ? 'PASS' : 'FAIL', `disk: ${n} rows before the kill (want 10200)`);
      line('KILLME', 'pg1 done; kill the app now, without closing the database');
    } else {
      const fs = new TinyFS('db', { durable, sb });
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
    line('FAIL', `${phase}: ${e?.message ?? e}\n${e?.stack ?? ''}`);
  }
  self.postMessage({ end: true });
};
