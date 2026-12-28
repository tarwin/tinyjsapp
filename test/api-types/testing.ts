/// <reference path="../../template/types/tiny.d.ts" />
// The types of a .test.ts file (see typed.ts for how to run it).
declare const test: TinyTest;

test('typed', { timeout: 1000 }, async ({ launch }) => {
  const app = await launch({ data: '/tmp/x', args: ['--new'], env: { A: 'b' } });
  const win = await app.window('two');
  await win.click('text=Add', { button: 'right', timeout: 10 });
  const n: number = await win.eval((a, b) => a + b.length, 1, 'x');
  const s: string = await win.eval(async () => document.title);
  await win.waitFor('Saved', { gone: true });
  await win.waitFor({ selector: '#a' });
  const rows = await app.call<{ id: number }[]>('rows', { n, s });
  const { path, width } = await win.snapshot();
  rows[0].id.toFixed(width); path.trim();
  await app.answerDialog(['/a', '/b']);
  // @ts-expect-error a string, or nothing
  await app.window(1);
  // @ts-expect-error left or right
  await win.click('#a', { button: 'middle' });
  // @ts-expect-error the wrong argument for the function
  await win.eval((a: number) => a, 'x');
});
test.only('one', ({ launch }) => launch());
test.skip('later', () => {});
export async function backend(app: TinyApp) { (await app.win.snapshot()).height.toFixed(); await app.window('x').snapshot('/tmp/a.png'); }
