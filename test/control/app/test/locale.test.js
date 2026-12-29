import assert from 'tjs:assert';

// The OS's settings, whatever they are here: right shape, and the time zone the
// page's own Intl uses. To see a change arrive, give it a command that makes one:
//   LOCALE_CHANGE='["timedatectl","set-timezone","Asia/Kolkata"]' tinyjs test test/locale.test.js
test('system.locale()', async ({ launch }) => {
  const app = await launch(), win = await app.window();
  const get = () => win.eval(async () => ({
    ...await tiny.system.locale(), can: (await tiny.system.capabilities()).locale !== false,
  }));
  const loc = await get();
  console.log('        ' + JSON.stringify(loc));
  const tag = /^[a-z]{2,3}(-[A-Za-z0-9]{2,8})*$/;
  assert.ok(loc.can);
  assert.ok(loc.languages.length && [...loc.languages, ...loc.system].every((l) => tag.test(l)), 'BCP 47 names');
  assert.eq(loc.language, loc.languages[0]);
  assert.ok(loc.region === null || /^[A-Z]{2}$/.test(loc.region), 'a country or null');
  // By the clock, since a zone can have two names (Asia/Calcutta, Asia/Kolkata)
  assert.ok(await win.eval((timeZone) => [0, 6].every((month) => {
    const d = new Date(2026, month, 5, 12);
    return d.toLocaleString('en', { timeZone }) === d.toLocaleString('en');
  }), loc.timeZone), 'the time zone the page has');
  if (!tjs.env.LOCALE_CHANGE) return;
  await win.eval(() => { window.heard = []; tiny.api.on('locale', (l) => heard.push(l)); });
  const p = tjs.spawn(JSON.parse(tjs.env.LOCALE_CHANGE), { stdin: 'ignore' });
  assert.eq((await p.wait()).exit_status, 0);
  await new Promise((r) => setTimeout(r, 3000));
  const heard = await win.eval(() => heard);
  console.log('        changed: ' + JSON.stringify(heard));
  const { can, ...now } = await get();
  assert.eq(heard, [now]);
});
