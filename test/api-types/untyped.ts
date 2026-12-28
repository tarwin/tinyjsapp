/// <reference path="../../template/types/tiny.d.ts" />
// An app that describes nothing: everything it could write before still compiles.
export const api: Record<string, TinyApiHandler> = { hi: async ({ name }) => 'hi ' + name };
export async function page(tiny: Tiny, app: TinyApp, name: string) {
  const r = await tiny.api.call('hi', { name: 'x' }); r.anything.goes;
  await tiny.api.call(name); await tiny.api.call(name, 5);
  tiny.api.on('tick', (d) => d.time); tiny.api.on(name, (d: { x: number }) => d.x);
  tiny.api.off('tick', () => {});
  app.push('tick', { time: 1 }); app.push('tick'); app.push(name, 1); app.window('two').push(name);
  const call: (method: string, params?: unknown) => Promise<any> = tiny.api.call; await call('hi');
  await tiny.fetch('https://x.test', { signal: AbortSignal.timeout(5) });
}
