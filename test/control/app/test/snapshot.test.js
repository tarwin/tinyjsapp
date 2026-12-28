import assert from 'tjs:assert';

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const view = (win) => win.eval(() => ({ w: innerWidth, h: innerHeight, seen: document.visibilityState }));

// A picture must leave the window as it was: size, and whether the page thinks
// it's visible. Windows has to wake a hidden page to take one.
for (const [away, back] of [['minimize', 'restore'], ['hide', 'show']]) {
  test(`snapshot of a window after ${away}()`, async ({ launch }) => {
    const app = await launch(), win = await app.window();
    const before = await view(win), first = await win.snapshot();
    await win.eval((m) => { tiny.win[m]({ app: false }); }, away);
    await sleep(900);
    const gone = await view(win);
    const p = await win.snapshot();
    assert.eq([p.width, p.height], [first.width, first.height]);
    await sleep(300);
    assert.eq(await view(win), gone);
    await win.eval((m) => { tiny.win[m](); }, back);
    await sleep(900);
    assert.eq(await view(win), before);
    await win.click('#card');
    assert.eq(await win.text('#out'), 'card');
    console.log(`        away: ${JSON.stringify(gone)}`);
    for (const f of [first, p]) await tjs.remove(f.path);
  });
}
