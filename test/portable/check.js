// "portable" (tinyjs.json): which folder a built Windows or Linux app keeps its
// data in, and when it falls back to the usual one. Headless, any OS:
//   bin/tjs run test/portable/check.js
// The real app: test/portable/win.py, linux.py, mac.py and TODO-verify.md.
// ci: any
const bridge = await import('../../runtime/bridge.js');
// The Windows permissions step needs a built app's launcher; win.py covers it.
const portableDataDir = (bundle, portable, secure = null) =>
  bridge.portableDataDir(bundle, portable, { secure, beside: false });
const LINUX = /linux/i.test(globalThis.navigator?.platform ?? '');

const root = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-portable-XXXXXX');
let fail = 0;
const check = (name, ok, detail = '') => { if (!ok) fail++; console.log(ok ? 'ok  ' : 'FAIL', name, ok ? '' : detail); };
const list = async (d) => { const out = []; for await (const e of await tjs.readDir(d)) out.push(e.name); return out; };

const off = `${root}/off`;
await tjs.makeDir(off);
check('off: null', (await portableDataDir(off, false)) === null);
check('no bundle: null', (await portableDataDir(null, true)) === null);
check('off: nothing created', (await list(off)).length === 0);

const on = `${root}/on`;
await tjs.makeDir(on);
check('no folder: null, and none made', (await portableDataDir(on, true)) === null && (await list(on)).length === 0);
await tjs.makeDir(on + '/data');
await tjs.makeDir(on + '/user/files', { recursive: true });
const d = await portableDataDir(on, true);
check('true: data/', d === on.replace(/\\/g, '/') + '/data', d);
check('probe file is gone', (await list(d)).length === 0);
check('not private: null', (await portableDataDir(on, true, async () => 'owned by another user')) === null);
const n = await portableDataDir(on, 'user\\files');
check('a named, nested folder', n === on.replace(/\\/g, '/') + '/user/files', n);

await tjs.writeFile(`${root}/on/blocked`, new Uint8Array(0));
check('a file, not a folder: null', (await portableDataDir(on, 'blocked')) === null);
const long = 'x'.repeat(125) + '/' + 'y'.repeat(125);
await tjs.makeDir(`${on}/${long}`, { recursive: true }).catch(() => {});
if (tjs.env.OS === 'Windows_NT') check('too long for the launcher: null', (await portableDataDir(on, long)) === null);
if (tjs.env.OS !== 'Windows_NT') {
  await tjs.makeDir(on + '/ro');
  await tjs.chmod(on + '/ro', 0o500);
  check('unwritable: null', (await portableDataDir(on, 'ro')) === null);
}

// Linux: beside the app's folder, named after the app, and private.
const beside = (bundle, portable, opts = {}) =>
  bridge.portableDataDir(bundle, portable, { beside: true, title: 'My App', secure: null, ...opts });
const shelf = `${root}/shelf`;
const shelfFwd = shelf.replace(/\\/g, '/');   // what portableDataDir returns on Windows
await tjs.makeDir(shelf + '/MyApp', { recursive: true });
check('beside: no folder, null', (await beside(shelf + '/MyApp', true)) === null);
await tjs.makeDir(shelf + '/MyApp/My App Data');
check('beside: not a folder inside', (await beside(shelf + '/MyApp', true)) === null);
await tjs.makeDir(shelf + '/My App Data');
const b = await beside(shelf + '/MyApp/', true);
check('beside: "<title> Data" next to it', b === shelfFwd + '/My App Data', b);
await tjs.makeDir(shelf + '/stuff');
const st = await beside(shelf + '/MyApp', 'stuff');
check('beside: a named folder', st === shelfFwd + '/stuff', st);
if (LINUX) {
  const priv = { secure: undefined };      // the real Linux checks
  await tjs.chmod(shelf + '/My App Data', 0o755);
  check('linux: made private', (await beside(shelf + '/MyApp', true, priv)) === shelf + '/My App Data' &&
    ((await tjs.stat(shelf + '/My App Data')).mode & 0o777) === 0o700);
  await tjs.makeDir(`${root}/elsewhere`);
  await tjs.symlink(`${root}/elsewhere`, shelf + '/linked');
  check('linux: a link is refused', (await beside(shelf + '/MyApp', 'linked', priv)) === null);
  check('linux: and left alone', ((await tjs.stat(`${root}/elsewhere`)).mode & 0o777) !== 0o700);
}

const inst = bridge.portableInstance;
check('instance: not portable adds nothing', (await inst(null)) === '');
check('instance: same folder, same name', (await inst(d)) === (await inst(d)) && /^-[0-9a-f]{12}$/.test(await inst(d)));
check('instance: another folder, another name', (await inst(d)) !== (await inst(n)));

await tjs.remove(root, { recursive: true });
console.log(fail ? `${fail} FAILED` : 'PASS');
tjs.exit(fail ? 1 : 0);
