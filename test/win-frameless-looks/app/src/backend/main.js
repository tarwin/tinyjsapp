// Frameless windows still LOOK right with WS_CAPTION on (#130). See ../../../README.md.
// Drives each case and calls ../../../cap.ps1 to grab real screen pixels.
// Prints `frameless-looks: PASS|FAIL|INFO …` to the dev console; images and
// JSON land in $FL_OUT (default: the rig's out/ folder).
const out = (kind, msg) => console.log(`frameless-looks: ${kind} ${msg}`);
const check = (ok, msg) => out(ok ? 'PASS' : 'FAIL', msg);
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
const RIG = tjs.env.FL_RIG;           // absolute path of test/win-frameless-looks
const OUT = tjs.env.FL_OUT || RIG + '/out';
const ready = new Set();

export const api = { ready(id) { ready.add(id); return true; } };

async function cap(cmd, title, file, ms = 0) {
  const argv = ['powershell.exe', '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File',
    RIG + '/cap.ps1', cmd, title, OUT + '/' + file, String(ms)];
  const launcher = tjs.env.TINYJS_LAUNCHER;
  const p = tjs.spawn(launcher ? [launcher, '--run', ...argv] : argv,
    { stdin: 'ignore', stdout: 'ignore', stderr: 'ignore' });
  await p.wait();
}
async function readJson(file) {
  try { return JSON.parse(new TextDecoder().decode(await tjs.readFile(OUT + '/' + file)).replace(/^\uFEFF/, '')); }
  catch (e) { return { error: String(e) }; }
}
const st = (app, id) => app.window(id).getState().catch(() => null);

const KIDS = {
  'fl-square': { x: 600, y: 40, chrome: { squareCorners: true } },
  'fl-trans': { x: 600, y: 360, chrome: { frame: false, transparent: true } },
  'fl-close': { x: 1000, y: 40, chrome: { frame: false, windowControls: ['close'] } },
};

export function init(app) {
  (async () => {
    if (!RIG) { out('FAIL', 'set FL_RIG to the rig folder'); return; }
    try { await tjs.makeDir(OUT, { recursive: true }); } catch {}
    app.window('main').setPosition(40, 40);
    await wait(800);
    for (const [id, o] of Object.entries(KIDS))
      app.win.open(id, { page: id === 'fl-trans' ? 'trans.html' : 'kid.html', title: id,
        size: '360x260', x: o.x, y: o.y, chrome: o.chrome });
    for (let i = 0; i < 60 && ready.size < 3; i++) await wait(250);
    check(ready.size === 3, 'all three kids loaded');
    await wait(800);

    // 1. How each window looks, focused and not.
    for (const id of ['main', ...Object.keys(KIDS)]) {
      const title = id === 'main' ? 'fl-main' : id;
      app.window(id).show();
      await wait(600);
      await cap('shot', title, `${title}-focused.png`);
      app.window(id === 'main' ? 'fl-square' : 'main').show();
      await wait(600);
      await cap('shot', title, `${title}-unfocused.png`);
    }
    out('INFO', 'shots written to ' + OUT);
    // Every frameless window keeps WS_CAPTION; only close-only lacks the
    // minimize box (so a taskbar click can't minimize it, by design).
    for (const t of ['fl-main', ...Object.keys(KIDS)]) {
      const s = await readJson(`${t}-focused.png.json`);
      check(s.caption === true, `${t} has WS_CAPTION (style ${s.style})`);
      check(s.minimizeBox === (t !== 'fl-close'), `${t} minimize box ${s.minimizeBox ? 'on' : 'off'}`);
    }

    // 2. Focus ping-pong while the top rows of two windows are sampled.
    for (const [a, b] of [['main', 'fl-square'], ['fl-close', 'fl-trans']]) {
      const ta = a === 'main' ? 'fl-main' : a;
      const watch = [cap('strip', ta, `${ta}-strip.json`, 5000), cap('strip', b, `${b}-strip.json`, 5000)];
      await wait(1500);              // powershell start-up + Add-Type
      const seen = [];
      for (let i = 0; i < 8; i++) {
        app.window(i % 2 ? b : a).show(); await wait(300);
        seen.push((await st(app, i % 2 ? b : a))?.focused ? 1 : 0);
      }
      out('INFO', `${a}/${b} focused after each show: ${seen.join('')}`);
      await Promise.all(watch);
      for (const t of [ta, b]) {
        const r = await readJson(`${t}-strip.json`);
        out('INFO', `${t} strip: ` + JSON.stringify(r));
        // fl-trans: the top rows are the desktop behind, which may change; info only
        if (t !== 'fl-trans') check(r.frames > 10 && r.bad === 0, `${t}: no title-bar strip in ${r.frames} frames of focus changes`);
      }
    }

    // 3. Fullscreen in and out on frameless main.
    const m0 = await st(app, 'main');
    app.setFullscreen(true);
    await wait(1200);
    const mf = await st(app, 'main');
    out('INFO', 'main fullscreen: ' + JSON.stringify({ w: mf?.width, h: mf?.height, outer: mf?.outer, fs: mf?.fullscreen }));
    await cap('shot', 'fl-main', 'fl-main-fullscreen.png');
    app.setFullscreen(false);
    await wait(1200);
    const m1 = await st(app, 'main');
    out('INFO', 'main after fullscreen: ' + JSON.stringify({ w: m1?.width, h: m1?.height, outer: m1?.outer }) + ' before: ' + JSON.stringify({ w: m0?.width, h: m0?.height, outer: m0?.outer }));
    check(m1 && m0 && m1.width === m0.width && m1.height === m0.height, 'main page size back to what it was');
    check(m1 && m0 && JSON.stringify(m1.outer) === JSON.stringify(m0.outer), 'main outer back to what it was (no title bar)');
    app.window('main').show();
    await wait(600);
    await cap('shot', 'fl-main', 'fl-main-after-fullscreen.png');
    // getState still says 500x400 when the page came back short, so look.
    await cap('strip-bottom', 'fl-main', 'fl-main-bottom.json', 300);
    const bot = await readJson('fl-main-bottom.json');
    out('INFO', 'main bottom after fullscreen: ' + JSON.stringify(bot));
    check(bot.frames > 0 && bot.bad === 0, 'main page reaches the bottom edge after fullscreen (no band)');
    out('INFO', 'done');
  })().catch((e) => out('FAIL', 'threw: ' + (e?.message ?? e)));
}
