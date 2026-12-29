/// <reference path="../../template/types/tiny.d.ts" />
// An app that describes its api and events. Every @ts-expect-error below has
// to be an error, or tsc fails:
//   tsc --noEmit --strict --target es2022 --lib es2022,dom test/api-types/typed.ts
//   tsc --noEmit --strict --target es2022 --lib es2022,dom test/api-types/untyped.ts
export interface Api {
  add(p: { a: number; b: number }): number;
  notes(): { id: string; title: string }[];
  save(p: { text: string }): Promise<boolean>;
  find(p?: { q: string }): string | null;
}
declare global {
  interface TinyApiRegistry extends Api {}
  interface TinyEventRegistry { tick: { time: string }; done: undefined }
}
type Equal<A, B> = (<T>() => T extends A ? 1 : 2) extends (<T>() => T extends B ? 1 : 2) ? true : false;
const same = <A, B>(_: Equal<A, B>) => {};

export const api = {
  add: ({ a, b }) => a + b,
  notes: async (_p, app) => { app.setTitle('x'); return [{ id: '1', title: 't' }]; },
  save: async ({ text }, _app, meta) => text.length > 0 && meta.window === 'main',
  find: (p) => p?.q ?? null,
} satisfies TinyApiFor<Api>;

export async function page(tiny: Tiny, app: TinyApp, win: TinyWindowHandle) {
  const sum = await tiny.api.call('add', { a: 1, b: 2 }); same<typeof sum, number>(true);
  const notes = await tiny.api.call('notes'); same<typeof notes, { id: string; title: string }[]>(true);
  const saved = await tiny.api.call('save', { text: '' }); same<typeof saved, boolean>(true);
  const found = await tiny.api.call('find'); same<typeof found, string | null>(true);
  await tiny.api.call('ping');
  // @ts-expect-error wrong parameter type
  await tiny.api.call('add', { a: '1', b: 2 });
  // @ts-expect-error a required parameter is missing
  await tiny.api.call('add');
  // @ts-expect-error no such method
  await tiny.api.call('ad', { a: 1, b: 2 });

  const o = { tokenUrl: '', clientId: '' };
  const tokens = await tiny.app.oauth.signIn({ ...o, authorizeUrl: '', scopes: ['a'] }); same<typeof tokens.expiresAt, number | null>(true);
  await app.oauth.refresh(o, tokens.refreshToken!);
  // @ts-expect-error authorizeUrl is missing
  await app.oauth.signIn(o);

  const off = tiny.api.on('tick', (d) => { same<typeof d, { time: string }>(true); }); off();
  tiny.api.on('menu', ({ id }) => id);   // not listed: untyped, as before
  // @ts-expect-error the listener wants something else
  tiny.api.on('tick', (d: { time: number }) => d);
  app.push('tick', { time: 'now' }); win.push('tick', { time: 'now' }); app.push('other', 1); app.push('other');
  // @ts-expect-error wrong data
  app.push('tick', { time: 1 });
  // @ts-expect-error wrong data
  win.push('tick');
}
// @ts-expect-error a method is missing
export const missing = { add: () => 1 } satisfies TinyApiFor<Api>;
export const wrong = {
  ...api,
  // @ts-expect-error wrong return type
  add: () => 'three',
} satisfies TinyApiFor<Api>;
export const onError = (err: TinyErrorInfo) => { const s: 'page' | 'crash' | 'backend' | 'last-run' = err.source; return s; };
