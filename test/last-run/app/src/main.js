// Started and killed by ../../run.js. LR_OUT: a file it reads. LR_DO: how to end.
import { appendFile } from './append.js';
const out = tjs.env.LR_OUT;
const say = (o) => appendFile(out, JSON.stringify(o) + '\n');
let ready = false;
export const api = {};
export async function onError(err) {
  await say({ error: { ...err, stack: undefined }, ready });
}
export async function onQuit() { await say({ quit: true }); }
export async function init(app) {
  ready = true;
  console.log('doing: ' + tjs.env.LR_DO);
  await new Promise((r) => setTimeout(r, 1500));   // the report, if there is one, comes first
  await say({ started: true, pid: tjs.pid });
  if (tjs.env.LR_DO === 'quit') app.quit();
  if (tjs.env.LR_DO === 'exit') tjs.exit(0);
  if (tjs.env.LR_DO === 'throw') setTimeout(() => { throw new Error('boom'); }, 0);
}
