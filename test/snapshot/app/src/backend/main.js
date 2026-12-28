// app.window(id).snapshot(): what each window state gives. Logs one JSON line
// per case and quits. Colours: main blue, others green, a red square bottom right.
const LOG = tjs.tmpDir + '/tinyjs-snapshot.log';
const lines = [];
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
export async function init(app) {
  const out = tjs.env.SNAP_DIR || tjs.tmpDir;
  const note = async (what, f) => {
    const t = Date.now();
    let r; try { r = await f(); } catch (e) { r = { error: e.message }; }
    if (r?.path) r.bytes = (await tjs.stat(r.path)).size;
    lines.push(JSON.stringify({ what, ms: Date.now() - t, ...r }));
    await tjs.writeFile(LOG, new TextEncoder().encode(lines.join('\n') + '\n'));
  };
  await sleep(2500);
  await note('main', () => app.win.snapshot(out + '/snap-main é.png'));
  await note('temp', () => app.win.snapshot());
  app.win.open('two', { page: 'second.html', size: "300x200" });
  await sleep(2000);
  await note('second', () => app.window('two').snapshot(out + '/snap-second.png'));
  app.window('two').hide(); await sleep(800);
  await note('hidden', () => app.window('two').snapshot(out + '/snap-hidden.png'));
  app.win.open('three', { page: 'second.html', size: "300x200", show: false });
  await sleep(2000);
  await note('never shown', () => app.window('three').snapshot(out + '/snap-never.png'));
  app.win.minimize(); await sleep(1200);
  await note('minimized', () => app.win.snapshot(out + '/snap-min.png'));
  await note('no such window', () => app.window('nope').snapshot());
  await note('bad path', () => app.win.snapshot(out + '/no/such/folder/x.png'));
  app.quit();
}
