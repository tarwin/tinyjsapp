// Driven by ../../run.js: OA_JOBS is a file with one sign-in per line.
const OUT = tjs.env.OA_OUT;
let app, chain = Promise.resolve();
const say = (o) => (chain = chain.then(async () => {
  const f = await tjs.open(OUT, 'a');
  try { await f.write(new TextEncoder().encode(JSON.stringify(o) + '\n')); } finally { await f.close(); }
}));
export const api = { say: async (o) => { await say(o); return true; } };
export const onOpenUrl = (url) => say({ hook: url });
export async function init(a) {
  app = a;
  await new Promise((r) => setTimeout(r, 1500));   // the page listens
  for (const { from, options } of JSON.parse(tjs.env.OA_JOBS)) {
    if (from === 'page') { app.push('sign-in-page', options); await new Promise((r) => setTimeout(r, 6000)); continue; }
    try { await say({ result: { ok: await app.oauth.signIn(options) } }); } catch (e) { await say({ result: { error: e.message, code: e.code } }); }
  }
  await say({ done: true });
  setInterval(() => tjs.stat(OUT + '.quit').then(() => app.quit(), () => {}), 200);
}
