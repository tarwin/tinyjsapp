import assert from 'tjs:assert';

test('adds a note, and keeps it over a restart', async ({ launch }) => {
  let app = await launch();
  let win = await app.window();
  assert.eq(await app.call('notes'), []);
  await win.type('#t', 'Mjölk "2 l"');
  await win.click('text=Add');
  await win.waitFor('Mjölk "2 l"');
  await win.waitFor({ selector: '#list li' });
  assert.eq((await app.call('notes')).map((n) => n.text), ['Mjölk "2 l"']);
  assert.eq((await app.call('notes'))[0].at, '1970-01-01T00:00:00.000Z');
  await win.type('#t', 'by Enter', { submit: true });
  await win.waitFor('by Enter');
  await win.eval(() => localStorage.setItem('k', 'v'));
  const { data } = app;
  await app.quit();
  // quit() removes the folder it made, so this one starts empty again
  app = await launch({ data: data + '-kept' });
  win = await app.window();
  assert.eq(await app.call('notes'), []);
  assert.eq(await win.eval(() => localStorage.getItem('k')), null);
  await app.call('add', { text: 'kept' });
  await win.eval(() => localStorage.setItem('k', 'kept'));
  await new Promise((r) => setTimeout(r, 1500));   // the engines write it a little later
  await app.quit();
  app = await launch({ data: data + '-kept' });
  win = await app.window();
  await win.waitFor('kept');
  assert.eq(await win.eval(() => localStorage.getItem('k')), 'kept');
  await app.quit();
  await tjs.remove(data + '-kept', { recursive: true }).catch(() => {});
});

test('reads a page', async ({ launch }) => {
  const win = await (await launch()).window();
  const o = await win.outline();
  console.log(o.replace(/^/gm, '        '));
  assert.eq(o.split('Hide done').length, 2);
  for (const part of ['Notes (', '- heading "My notes" [level=1]', '- textbox "New note" [ref=e1]', '- button "Add"', '- checkbox "Hide done"',
    '- combobox "Sort"', '"By name" of ["By name","By date"]', '- textbox "Password"', ': (hidden)', '- clickable "A card to click"',
    '- textbox "Body"', '- button "Late" [disabled]', '- button "In a shadow"', 'text: nothing yet', '- link "Other page"'])
    assert.ok(o.includes(part), 'missing ' + part);
  assert.ok(!/secret|hunter2|Close/.test(o), 'shows what is hidden');
  assert.eq((await win.outline('#f')).split('\n').slice(1), ['- form', '  - textbox "New note" [ref=e1]', '  - button "Add" [ref=e2]']);
  assert.ok((await win.outline('h1')).endsWith('\n- heading "My notes" [level=1]'));
  assert.eq(await win.text('#out'), 'nothing yet');
  assert.eq(await win.count('button'), 8);
});

test('clicks, keys and fields', async ({ launch }) => {
  const app = await launch();
  const win = await app.window();
  const out = () => win.text('#out');
  await win.click('#card'); assert.eq(await out(), 'card');
  await win.click('#card', { double: true }); assert.eq(await out(), 'double');
  await win.click('#card', { button: 'right' }); assert.eq(await out(), 'right');
  await win.click('#done'); assert.eq(await out(), 'done true');
  await win.click('text=Hide done'); assert.eq(await out(), 'done false');
  await win.select('#sort', 'By date'); assert.eq(await out(), 'sort b');
  await win.press('cmd+k'); assert.eq(await out(), 'cmd k');
  await win.click('text=In a shadow'); assert.eq(await out(), 'shadow');
  await win.type('#rich', 'new text'); assert.eq(await win.text('#rich'), 'new text');
  await win.type('#num', '42'); assert.eq(await win.text('#num'), '42');
  await win.press('a', '#t'); await win.press('b'); await win.press('Backspace'); assert.eq(await win.text('#t'), 'a');
  await win.press('Tab'); assert.eq(await win.eval('document.activeElement.textContent'), 'Add');
  // waits: disabled, then covered
  await win.eval(() => { setTimeout(() => { document.getElementById('late').disabled = false; }, 400); });
  await win.click('#late'); assert.eq(await out(), 'late');
  await win.eval(() => { document.getElementById('cover').hidden = false; });
  await fails(win.click('#cov', { timeout: 300 }), /is in front of <button#cov> "Covered" \(after 0.3 s\)/);
  await win.click('text=Close');
  await win.click('#cov');
  await win.waitFor({ selector: '#cover', gone: true });
  await fails(win.click('#nope', { timeout: 200 }), /nothing matches "#nope"/);
  await fails(win.waitFor('no such text', { timeout: 200 }), /"no such text" isn't there/);
  await fails(win.click('e99'), /new outline/);
  await fails(win.click('a[['), /isn't a CSS selector/);
  await fails(win.type('#num', 'abc'), /doesn't take "abc"/);
  await fails(app.call('nope'), /has no api.nope/);
  await fails(app.call('boom'), /^boom$/);
});

test('eval', async ({ launch }) => {
  const win = await (await launch()).window();
  assert.eq(await win.eval('1 + 1 // two'), 2);
  assert.eq(await win.eval('const a = await tiny.api.call("notes"); return a.length'), 0);
  assert.eq(await win.eval((a, b) => a + b, 'x', 'é"\n'), 'xé"\n');
  assert.eq(await win.eval('document.querySelector("h1 em")'), '<em>notes</em>');
  assert.eq(await win.eval('undefined'), null);
  await fails(win.eval('1 +'), /syntax error/);
  await fails(win.eval('nope.x'), /nope/);
});

test('dialogs are answered, or cancelled', async ({ launch }) => {
  const app = await launch();
  const win = await app.window();
  for (const a of [true, 'Ada', false]) await app.answerDialog(a);
  await win.click('#ask');
  assert.eq(await win.text('#out'), 'page [true,"Ada",false]');
  for (const a of [true, true, '/tmp/a é.txt']) await app.answerDialog(a);
  await win.click('#native');
  await win.waitFor('native [true,"x","/tmp/a é.txt"]');
  await app.answerDialog('/tmp/b.txt'); await app.answerDialog(true);
  await win.click('#pick');
  await win.waitFor('backend ["/tmp/b.txt",true]');
  await win.click('#native');
  await win.waitFor('native [false,null,null]');
  await win.click('#ask');
  await win.waitFor('page [false,null,false]');
  const log = (await app.log()).map((l) => l.text);
  assert.ok(log.includes("hello from init { n: 1 }"), log);
  assert.ok(log.includes('openFile("") had no answer, so it was cancelled') && log.includes('confirm("Delete?")'), log);
});

test('menus, links, files, windows, pictures', async ({ launch }) => {
  const app = await launch();
  const win = await app.window();
  await app.menu('save'); await win.waitFor('menu save');
  await fails(app.menu('nope'), /no item/);
  await app.tray('t1'); await win.waitFor('tray t1');
  await app.tray(); await win.waitFor('tray null');
  await app.hotkey('h'); await win.waitFor('hotkey h');
  await app.openUrl('notes://x?y=1'); await win.waitFor('url notes://x?y=1');
  await app.openFiles(['/a b', '/c']); await win.waitFor('files /a b|/c');
  await app.dropFiles('/d'); await win.waitFor('drop /d');
  await win.click('#win');
  const two = await app.window('two');
  await two.click('text=Press');
  await two.waitFor('pressed');
  assert.eq((await app.windows()).map((w) => [w.id, w.title]), [['main', 'Notes'], ['two', 'Other']]);
  const p = await two.snapshot();
  assert.eq([...(await tjs.readFile(p.path)).subarray(1, 4)], [80, 78, 71]);
  await fails(two.snapshot('/no/such/folder/x.png'), /could not write/);
  // over a page load
  await win.click('text=Other page');
  await win.waitFor('The other page');
  await win.click('text=Back');
  await win.waitFor('My notes');
});

test.skip('skipped', () => {});

async function fails(p, re) {
  let e = null;
  try { await p; } catch (x) { e = x; }
  assert.ok(e && re.test(e.message), `expected ${re}, got ${e ? e.message : 'no error'}`);
}
