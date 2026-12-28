// `tinyjs mcp` from the outside, in both protocols: starts test/control/app,
// uses it, edits it, and ends it by closing stdin. Opens a window.
//   bin/tjs run test/control/mcp.js          (Windows: the script's full path)
const IS_WIN = tjs.env.OS === 'Windows_NT';
const root = new URL('../..', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1').replace(/\/?$/, '/');
const native = (p) => (IS_WIN ? p.replace(/\//g, '\\') : p);
const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };

// a copy, since the test edits it
const dir = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-mcp-test-XXXXXX');
async function copy(from, to) {
  await tjs.makeDir(to, { recursive: true });
  for await (const e of await tjs.readDir(from)) {
    if (e.name === '.build') continue;
    if (e.isDirectory) await copy(from + '/' + e.name, to + '/' + e.name);
    else await tjs.writeFile(to + '/' + e.name, await tjs.readFile(from + '/' + e.name));
  }
}
await copy(root + 'test/control/app', dir);

const p = tjs.spawn([tjs.exePath, 'run', native(root + 'cli.js'), 'mcp', native(dir)], { stdin: 'pipe', stdout: 'pipe', stderr: 'pipe' });
let err = '';
(async () => { for (const r = p.stderr.getReader(); ;) { const { value, done } = await r.read(); if (done) return; err += dec.decode(value); } })();
const w = p.stdin.getWriter(), rd = p.stdout.getReader();
let buf = '', seq = 0;
async function ask(method, params) {
  await w.write(enc.encode((method === null ? params : JSON.stringify({ jsonrpc: '2.0', id: ++seq, method, params })) + '\n'));
  while (!buf.includes('\n')) { const { value, done } = await rd.read(); if (done) throw new Error('mcp ended: ' + err); buf += dec.decode(value); }
  const line = buf.slice(0, buf.indexOf('\n'));
  buf = buf.slice(line.length + 1);
  return JSON.parse(line);
}
const _meta = { 'io.modelcontextprotocol/protocolVersion': '2026-07-28', 'io.modelcontextprotocol/clientCapabilities': {} };
const tool = async (name, args = {}) => (await ask('tools/call', { name, arguments: args, _meta })).result;
const text = async (name, args) => { const r = await tool(name, args); return (r.isError ? 'ERROR ' : '') + r.content[0].text; };

let r = await ask('initialize', { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: 'x', version: '1' } });
check('older protocol: initialize', r.result.protocolVersion === '2025-06-18' && r.result.serverInfo.name === 'tinyjs' && !('resultType' in r.result), r);
r = await ask('tools/list', {});
check('older protocol: tools', r.result.tools.length === 15 && !('ttlMs' in r.result) && r.result.tools.every((t) => t.inputSchema.type === 'object'), r);
r = await ask('server/discover', { _meta });
check('2026-07-28: discover', r.result.resultType === 'complete' && r.result.supportedVersions[0] === '2026-07-28', r);
r = await ask('tools/list', { _meta });
check('2026-07-28: tools', r.result.resultType === 'complete' && r.result.ttlMs > 0 && r.result.cacheScope === 'public', r);
r = await ask('tools/list', { _meta: { ..._meta, 'io.modelcontextprotocol/protocolVersion': '1900-01-01' } });
check('another protocol is refused', r.error?.code === -32022 && r.error.data.supported.includes('2026-07-28'), r);
check('an unknown method and bad JSON', (await ask('resources/list', { _meta })).error.code === -32601 && (await ask(null, '{')).error.code === -32700);
check('an unknown tool', (await ask('tools/call', { name: 'toString', arguments: {}, _meta })).error?.code === -32602);
check('a tool before the app runs', /^ERROR .*app_start/.test(await text('page_outline')));

let t = await text('app_start', { fresh_data: true });
check('app_start', /^Started\. Version 1\.2\.3, data in .*tinyjs-mcp-/.test(t) && /main: Notes .* 520x640/.test(t), t);
await text('page_type', { target: '#t', text: 'från en agent', submit: true });
check('page_type and page_wait', await text('page_wait', { text: 'från en agent' }) === 'It is there.');
t = await text('page_outline', { selector: '#list' });
check('page_outline', t.endsWith('- list\n  - listitem: från en agent') || t.endsWith('- list: från en agent'), t);
t = await text('backend_call', { method: 'notes' });
check('backend_call', JSON.parse(t)[0].text === 'från en agent', t);
r = await tool('page_screenshot');
check('page_screenshot', r.content[0].type === 'image' && atob(r.content[0].data).startsWith('\x89PNG') && /^\d+x\d+ pixels$/.test(r.content[1].text), r.content[1]);
check('an error says why', await text('page_click', { target: 'text=Nope', timeout: 200 }) === 'ERROR nothing on the page says "Nope" (after 0.2 s)');
check('a missing argument', await text('page_click') === 'ERROR page_click needs target');

const main = dir + '/src/backend/main.js';
await tjs.writeFile(main, enc.encode(dec.decode(await tjs.readFile(main)).replace('hello from init', 'hello again')));
for (let i = 0; i < 100 && !/hello again/.test(t = await text('app_log')); i++) await new Promise((x) => setTimeout(x, 100));
check('it follows a restart after an edit', /hello again/.test(t), t);
t = await text('page_outline', { selector: '#list' });
check('  with the same data', t.includes('från en agent'), t);

// Not by pid: txiki has no signal 0. The app holds its socket while it runs.
const { socket } = JSON.parse(dec.decode(await tjs.readFile(dir + '/.build/control.json')));
const alive = async () => {
  try { const c = await tjs.connect('pipe', socket); await c.opened; c.close(); return true; } catch { return false; }
};
check('the app is running', await alive());
await w.close();
const st = await p.wait();
for (let i = 0; i < 30 && await alive(); i++) await new Promise((x) => setTimeout(x, 100));
check('closing stdin ends both', st.exit_status === 0 && !(await alive()), [st, err]);
await new Promise((x) => setTimeout(x, 300));
await tjs.remove(dir, { recursive: true }).catch((e) => console.log('left behind:', dir, String(e)));
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
