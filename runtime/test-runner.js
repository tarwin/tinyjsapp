// Runs one test file for `tinyjs test`, in a process of its own (cli.js starts
// it with the options as JSON). A test starts the app with launch(), as
// `tinyjs dev` would but with an empty data folder, and drives it through
// runtime/testing.js.
import assert from 'tjs:assert';
import { inspect } from 'tjs:utils';
import { connect } from './control-client.js';

const opts = JSON.parse(tjs.args.at(-1));
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const dec = new TextDecoder();
const tests = [];

function test(name, options, fn) {
  if (typeof options === 'function') [options, fn] = [{}, options];
  if (typeof fn !== 'function') throw new TypeError('test(name, fn): fn must be a function');
  tests.push({ name: String(name), fn, ...options });
}
test.skip = (name) => { tests.push({ name: String(name), skip: true }); };
test.only = (name, options, fn) => { test(name, options, fn); tests.at(-1).only = true; };
globalThis.test = test;

// tjs:assert says only "should be equivalent", and its stack is one line. Add
// the two values and where the test called it.
const A = Object.getPrototypeOf(assert);
for (const name of Object.getOwnPropertyNames(A)) {
  const real = A[name];
  if (name === 'constructor' || typeof real !== 'function') continue;
  const pair = ['equal', 'equals', 'eq', 'deepEqual', 'is', 'same'].includes(name);
  A[name] = function (got, want, ...rest) {
    try { return real.call(this, got, want, ...rest); } catch (e) {
      if (pair && !e.message.includes('\n  got: ')) e.message += `\n  got:      ${inspect(got)}\n  expected: ${inspect(want)}`;   // eq calls equal
      e.stack = new Error().stack;
      throw e;
    }
  };
}

const code = (f, args) => (typeof f === 'function' ? `(${f})(${args.map((a) => JSON.stringify(a ?? null)).join(',')})` : String(f));

// The answer comes over a socket, so an error's own stack ends there. This one
// says which line of the test asked.
async function from(asked, promise) {
  try { return await promise; } catch (e) {
    e.stack = asked.stack;
    throw e;
  }
}

function windowOf(app, id) {
  const call = (op, p) => from(new Error(), app.conn.call(op, { window: id, ...p }));
  return {
    id,
    click: (target, o) => call('click', { ...o, target }),
    type: (target, text, o) => call('type', { ...o, target, text }),
    select: (target, value, o) => call('select', { ...o, target, value }),
    press: (key, target) => call('press', { key, target }),
    // waitFor('Saved') or waitFor({ selector, gone, timeout })
    waitFor: (what, o) => call('wait', typeof what === 'string' ? { ...o, text: what } : what),
    text: (target) => call('text', { target }),
    count: (selector) => call('count', { selector }),
    outline: (selector) => call('outline', { selector }),
    eval: (f, ...args) => call('eval', { code: code(f, args) }),
    snapshot: (path) => call('snapshot', { path }),
  };
}

// data: a folder to use and keep, for testing what survives a restart
async function launch(running, { data = null, args = [], env = {} } = {}) {
  const dir = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-test-XXXXXX');
  const dataDir = data ?? dir + '/data';
  await tjs.makeDir(dataDir, { recursive: true });
  const file = dir + '/control.json';
  let output = '';
  const child = tjs.spawn([tjs.exePath, 'run', opts.entry, ...args], { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe',
    env: { ...tjs.env, ...env, TINYJS_CONTROL_FILE: file, TINYJS_TEST_DATA: dataDir, TJS_HOME: dataDir, TINYJS_TEST: '1' } });
  for (const s of [child.stdout, child.stderr]) (async () => {
    for (const rd = s.getReader(); ;) {
      const { value, done } = await rd.read();
      if (done) return;
      output = (output + dec.decode(value)).slice(-20000);
    }
  })().catch(() => {});
  let exited = null;
  const done = child.wait().then((st) => { exited = st; });
  const app = { output: () => output, dir, done };
  running.push(app);
  app.quit = async () => {
    if (!exited) {
      try { await Promise.race([app.conn.call('quit'), sleep(2000)]); } catch {}
      await Promise.race([done, sleep(5000)]);
      if (!exited) { child.kill(); await Promise.race([done, sleep(3000)]); }
    }
    await tjs.remove(dir, { recursive: true }).catch(() => {});
  };
  for (const end = Date.now() + 30000; ;) {
    try { app.conn = await connect(file); break; } catch {}
    if (exited) throw new Error(`the app ended as it started (exit ${exited.exit_status ?? exited.term_signal})`);
    if (Date.now() > end) throw new Error('the app didn\'t start in 30 s');
    await sleep(50);
  }
  const call = (op, p) => from(new Error(), app.conn.call(op, p));
  return Object.assign(app, {
    data: dataDir,
    // Once its page has loaded. Waits for a window that is about to open.
    async window(id = 'main') { await call('eval_ready', { window: id }); return windowOf(app, id); },
    windows: () => call('windows'),
    call: (method, params) => call('call', { method, params }),
    answerDialog: (answer) => call('dialog', { answer }),
    menu: (id) => call('event', { kind: 'menu', value: id }),
    tray: (id) => call('event', { kind: 'tray', value: id }),
    hotkey: (id) => call('event', { kind: 'hotkey', value: id }),
    openUrl: (url) => call('event', { kind: 'open-url', value: url }),
    openFiles: (paths) => call('event', { kind: 'open-files', value: paths }),
    dropFiles: (paths) => call('event', { kind: 'drop', value: paths }),
    log: async () => (await call('log', { lines: 2000 })).lines,
  });
}

const ms = (t) => (t < 1000 ? `${t} ms` : `${(t / 1000).toFixed(1)} s`);
const indent = (s, by = '        ') => String(s).trimEnd().split('\n').map((l) => by + l).join('\n');

await import(opts.url);
const only = tests.some((t) => t.only);
let passed = 0, failed = 0, skipped = 0;
for (const t of tests) {
  if (t.skip || (only && !t.only) || (opts.grep && !t.name.toLowerCase().includes(opts.grep.toLowerCase()))) {
    skipped++;
    if (t.skip) console.log(`  skip  ${t.name}`);
    continue;
  }
  const running = [];
  const from = Date.now();
  let timer, error = null;
  try {
    const limit = t.timeout ?? 30000;
    await Promise.race([
      (async () => t.fn({ launch: (o) => launch(running, o) }))(),
      new Promise((_, no) => { timer = setTimeout(() => no(new Error(`the test took more than ${ms(limit)}`)), limit); }),
    ]);
  } catch (e) { error = e ?? new Error('threw nothing'); }
  clearTimeout(timer);
  if (error) {
    failed++;
    console.log(`  FAIL  ${t.name} (${ms(Date.now() - from)})`);
    console.log(indent(error.message ?? error));
    const at = String(error.stack ?? '').split('\n').filter((l) => l.includes(opts.name)).slice(0, 3).map((l) => l.trim().replaceAll(opts.dir + '/', ''));
    if (at.length) console.log(indent(at.join('\n'), '          '));
    for (const [i, a] of running.entries()) {
      if (a.conn && !a.conn.closed) {
        const png = `${opts.shots}/${(t.name.replace(/[^\p{L}\p{N}]+/gu, '-').slice(0, 60) || 'test') + (i ? '-' + (i + 1) : '')}.png`;
        await tjs.makeDir(opts.shots, { recursive: true }).catch(() => {});
        const got = await Promise.race([a.conn.call('snapshot', { path: png }).catch(() => null), sleep(5000)]);
        if (got) console.log(`        picture: ${png.replace(opts.dir + '/', '')}`);
      }
      if (a.output().trim()) console.log('        the app printed:\n' + indent(a.output().trimEnd().split('\n').slice(-20).join('\n'), '          '));
    }
  } else {
    passed++;
    console.log(`  ok    ${t.name} (${ms(Date.now() - from)})`);
  }
  for (const a of running) await a.quit();
}
if (!tests.length) console.log('  no tests in it: use test(name, async ({ launch }) => { … })');
await tjs.writeFile(opts.result, new TextEncoder().encode(JSON.stringify({ passed, failed, skipped })));
tjs.exit(failed ? 1 : 0);
