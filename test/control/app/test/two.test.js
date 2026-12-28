import assert from 'tjs:assert';

test('two copies at once', async ({ launch }) => {
  const a = await launch(), b = await launch();
  await a.call('add', { text: 'only in a' });
  assert.eq((await b.call('notes')).length, 0);
  const wa = await a.window(), wb = await b.window();
  await wa.eval(() => localStorage.setItem('x', 'a'));
  assert.eq(await wb.eval(() => localStorage.getItem('x')), null);
});
