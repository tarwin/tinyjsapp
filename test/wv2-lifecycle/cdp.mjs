// node cdp.mjs <port> <title-substring|browser> <js expression | Method:{json}>
// Evaluates the expression in the first page whose title contains the
// substring (awaiting a promise, printing the JSON result). `browser` sends a
// raw CDP method to the browser target instead, e.g.
//   node cdp.mjs 9333 browser 'SystemInfo.getProcessInfo:{}'
// and a `Method:{json}` expression on a page target sends that method raw.
const [port, match, expr] = process.argv.slice(2);
const base = `http://127.0.0.1:${port}`;
let ws;
if (match === 'browser') {
  ws = (await (await fetch(base + '/json/version')).json()).webSocketDebuggerUrl;
} else {
  const list = await (await fetch(base + '/json')).json();
  const t = list.find((x) => x.type === 'page' && x.title.includes(match));
  if (!t) { console.error('no page matching', match, list.map((x) => x.title)); process.exit(2); }
  ws = t.webSocketDebuggerUrl;
}
const sock = new WebSocket(ws);
await new Promise((r, j) => { sock.onopen = r; sock.onerror = j; });
const m = /^([A-Z][A-Za-z]+\.[A-Za-z]+):(\{.*\})$/s.exec(expr);
const msg = m
  ? { id: 1, method: m[1], params: JSON.parse(m[2]) }
  : { id: 1, method: 'Runtime.evaluate', params: { expression: expr, awaitPromise: true, returnByValue: true } };
sock.send(JSON.stringify(msg));
const timer = setTimeout(() => { console.log('(no reply in 5s)'); process.exit(3); }, 5000);
sock.onmessage = (ev) => {
  const d = JSON.parse(ev.data);
  if (d.id !== 1) return;
  clearTimeout(timer);
  const r = d.result?.result;
  if (d.error) console.log('ERROR', JSON.stringify(d.error));
  else if (r) console.log(r.subtype === 'error' ? 'THROW ' + r.description : JSON.stringify(r.value));
  else console.log(JSON.stringify(d.result));
  process.exit(0);
};
