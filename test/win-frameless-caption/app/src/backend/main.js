// Frameless windows keep their caption style (#130). See ../../README.md.
// Prints `frameless-caption: PASS|FAIL|INFO …` lines to the dev console.
const out = (kind, msg) => console.log(`frameless-caption: ${kind} ${msg}`);
const check = (ok, msg) => out(ok ? 'PASS' : 'FAIL', msg);
const wait = (ms) => new Promise((r) => setTimeout(r, ms));
let kidReady = false, box = null;

export const api = {
  kidReady() { kidReady = true; return true; },
  pageBox(b) { box = b; return true; },
};

const st = (app, id) => app.window(id).getState().catch(() => null);
const pageBox = async (app) => {
  box = null;
  app.window('kid').eval("tiny.api.call('pageBox', pageBox())");
  for (let i = 0; i < 20 && !box; i++) await wait(100);
  return box;
};
const sized = (s, w, h) => s && Math.abs(s.width - w) <= 1 && Math.abs(s.height - h) <= 1;

export function init(app) {
  (async () => {
    await wait(800);
    let m = await st(app, 'main');
    out('INFO', 'main: ' + JSON.stringify({ w: m?.width, h: m?.height, outer: m?.outer, chrome: m?.chrome?.frame }));
    check(m && m.chrome?.frame === false, 'main reports frame: false');
    check(sized(m, 500, 400), 'main page is the declared 500x400');
    // main keeps its (invisible) left/right/bottom resize borders on Windows,
    // so outer is a few px bigger — but a title bar would be 30+ tall.
    check(m && m.outer && m.outer.height - m.height < 20,
      'main has no title bar above the page (outer ' + JSON.stringify(m?.outer) + ')');

    app.win.open('kid', { page: 'kid.html', title: 'kid', size: '400x300', chrome: { frame: false } });
    for (let i = 0; i < 40 && !kidReady; i++) await wait(250);
    await wait(300);
    let k = await st(app, 'kid');
    out('INFO', 'kid: ' + JSON.stringify({ w: k?.width, h: k?.height, outer: k?.outer }));
    check(k && k.chrome?.frame === false, 'kid reports frame: false');
    check(sized(k, 400, 300), 'kid page is the asked 400x300');
    check(k && k.outer && k.outer.width === k.width && k.outer.height === k.height, 'kid outer == page');
    let b = await pageBox(app);
    check(b && b.w === 400 && b.h === 300, 'kid page sees 400x300 (' + JSON.stringify(b) + ')');

    app.window('kid').zoom();
    await wait(900);
    b = await pageBox(app);
    out('INFO', 'kid maximized page box: ' + JSON.stringify(b));
    check(b && b.w <= b.aw && b.h <= b.ah && b.w >= b.aw - 2 && b.h >= b.ah - 2,
      'maximized kid fills the work area exactly, no edge off-screen');
    app.window('kid').zoom();
    await wait(900);
    k = await st(app, 'kid');
    check(sized(k, 400, 300), 'un-maximized kid is back to 400x300');

    app.window('kid').minimize();
    await wait(700);
    k = await st(app, 'kid');
    check(k && k.minimized === true, 'kid minimizes');
    app.window('kid').restore();
    await wait(700);
    k = await st(app, 'kid');
    check(k && k.minimized === false && sized(k, 400, 300), 'kid restores at 400x300');

    app.window('kid').setChrome({ frame: true });
    await wait(500);
    k = await st(app, 'kid');
    out('INFO', 'kid titled: ' + JSON.stringify({ w: k?.width, h: k?.height, outer: k?.outer }));
    check(k && k.chrome?.frame === true, 'setChrome({ frame: true }) reports frame: true');
    check(sized(k, 400, 300), 'titled kid keeps its 400x300 page');
    check(k && k.outer && k.outer.height > k.height, 'titled kid has a title bar above the page');
    app.window('kid').setChrome({ frame: false });
    await wait(500);
    k = await st(app, 'kid');
    check(k && k.chrome?.frame === false && sized(k, 400, 300), 'frameless again, still 400x300');
    check(k && k.outer && k.outer.height === k.height, 'and the title bar is gone again');

    app.setChrome({ frame: true });
    await wait(500);
    m = await st(app, 'main');
    check(m && m.chrome?.frame === true && sized(m, 500, 400), 'main titled keeps 500x400');
    check(m && m.outer && m.outer.height - m.height >= 20, 'titled main has a title bar');
    app.setChrome({ frame: false });
    await wait(500);
    m = await st(app, 'main');
    check(m && m.chrome?.frame === false && sized(m, 500, 400), 'main frameless again, 500x400');
    out('INFO', 'done. By eye: taskbar click on the front window minimizes it (animated), again restores it.');
  })().catch((e) => out('FAIL', 'threw: ' + (e?.message ?? e)));
}
