// The txiki.js fixes tinyjs relies on, and the redirect rules bridge.js adds on
// top. Pure tjs, so it runs the same on macOS, Linux and Windows:
//
//   bin/tjs run test/fetch/check.js            (Windows: bin\tjs.exe)
//   bin/tjs run test/fetch/check.js --offline  (skips the real hosts)
//
// The listeners are raw TCP on purpose: tjs.serve normalizes `//` to `/`, which
// hid the root-path bug (TODO-txiki.md). Two ports means two origins.
//
// "upstream:" lines are report-only. They say whether native fetch still has a
// bug bridge.js works around; once one reads "fixed", that rule can go.
// ci: any --offline

await import('../../runtime/bridge.js');

const enc = new TextEncoder(), dec = new TextDecoder();
const offline = tjs.args.includes('--offline');
const IS_WIN = tjs.env.OS === 'Windows_NT';
const seen = [];

function serve(info, other) {
  const handle = async (conn) => {
    const { readable, writable } = await conn.opened;
    const rd = readable.getReader(), wr = writable.getWriter();
    let buf = new Uint8Array(0), at = -1;
    const more = async () => {
      const { value, done } = await rd.read().catch(() => ({ done: true }));
      if (done) return false;
      const n = new Uint8Array(buf.length + value.length);
      n.set(buf); n.set(value, buf.length); buf = n;
      return true;
    };
    while ((at = dec.decode(buf).indexOf('\r\n\r\n')) < 0) if (!(await more())) return;
    const head = dec.decode(buf.subarray(0, at));
    const len = +(/\r\ncontent-length: *(\d+)/i.exec(head)?.[1] ?? 0);
    while (buf.length < at + 4 + len) if (!(await more())) break;
    const body = dec.decode(buf.subarray(at + 4, at + 4 + len));
    const line = head.split('\r\n')[0], path = line.split(' ')[1];
    const rec = { port: info.localPort, line, head: head.toLowerCase(), body };
    seen.push(rec);
    const reply = (status, extra = '', text = '') => wr.write(enc.encode(
      `HTTP/1.1 ${status}\r\n${extra}content-length: ${enc.encode(text).length}\r\nconnection: close\r\n\r\n${text}`));
    const to = (status, where) => reply(status, `location: ${where}\r\n`);
    if (path === '/cross') await to('302 Found', `http://127.0.0.1:${other()}/landed`);
    else if (path === '/cross307') await to('307 Temporary Redirect', `http://127.0.0.1:${other()}/landed`);
    else if (path === '/same') await to('302 Found', '/landed');
    else if (path === '/toroot') await to('302 Found', '/');
    else if (path === '/p303') await to('303 See Other', '/landed');
    else if (path === '/p301') await to('301 Moved Permanently', '/landed');
    else if (path === '/p308') await to('308 Permanent Redirect', '/landed');
    else if (path === '/tofile') await to('302 Found', 'file:///etc/passwd');
    else if (path === '/loop') await to('302 Found', '/loop');
    // Native fetch sends `pragma:` and curl doesn't, so this closes on the
    // runtime's attempt and answers curl's.
    else if (path.startsWith('/nativedrop') && /\r\npragma:/i.test(head)) { /* close below */ }
    else if (path === '/nativedrop/redirect') await to('302 Found', '/landed');
    else if (path === '/nativedrop/404') await reply('404 Not Found', '', 'nope');
    else if (path === '/nativedrop/stream') {
      await wr.write(enc.encode('HTTP/1.1 200 OK\r\ncontent-type: audio/mpeg\r\nconnection: close\r\n\r\nfirst'));
      try { for (;;) { await wr.write(new Uint8Array(4096)); await new Promise((r) => setTimeout(r, 20)); } } catch {}
    } else if (path === '/nativedrop/lf') {
      await wr.write(enc.encode('HTTP/1.1 200 OK\nx-lf: 1\nconnection: close\n\nbody'));
    } else if (path === '/nativedrop/badname') {
      await wr.write(enc.encode('HTTP/1.1 200 OK\r\nbad name: 1\r\nconnection: close\r\n\r\nbody'));
    } else if (path === '/nativedrop/endless') {
      await wr.write(enc.encode('HTTP/1.1 200 OK\r\n'));
      try { for (;;) { await wr.write(enc.encode('x-a: ' + 'a'.repeat(8000) + '\r\n')); await new Promise((r) => setTimeout(r, 1)); } } catch {}
    } else if (path === '/dropall') { /* close below */ }
    else if (path === '/stream') {
      await wr.write(enc.encode('HTTP/1.1 200 OK\r\ncontent-type: audio/mpeg\r\nconnection: close\r\n\r\n'));
      try { for (;;) { await wr.write(new Uint8Array(4096)); await new Promise((r) => setTimeout(r, 20)); } } catch {}
    } else if (path === '/hold' || path === '/nativedrop/hold') {
      while (await more()); // until the client goes
      rec.gone = true;
      return;
    }
    else await reply('200 OK', '', `${line}|${body.length}`);
    await wr.close().catch(() => {});
  };
  (async () => {
    const accept = info.readable.getReader();
    for (;;) {
      const { value, done } = await accept.read();
      if (done) break;
      handle(value).catch(() => {});
    }
  })();
}

const a = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
const b = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
serve(a, () => b.localPort);
serve(b, () => a.localPort);
const A = `http://127.0.0.1:${a.localPort}`;

// A server that keeps connections open, as nearly every real one does. The
// listeners above all answer `connection: close`, which is what let the pooling
// regressions in 26.11.0 through (TODO-txiki.md).
const kaConns = { n: 0 };
const kaSeen = [];
const k = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
(async () => {
  const accept = k.readable.getReader();
  for (;;) {
    const { value, done } = await accept.read();
    if (done) break;
    kaConns.n++;
    (async (conn) => {
      const { readable, writable } = await conn.opened;
      const rd = readable.getReader(), wr = writable.getWriter();
      let text = '';
      for (;;) {
        while (!text.includes('\r\n\r\n')) {
          const { value: v, done: d } = await rd.read().catch(() => ({ done: true }));
          if (d) return;
          text += dec.decode(v);
        }
        const at = text.indexOf('\r\n\r\n');
        const head = text.slice(0, at);
        text = text.slice(at + 4);
        const line = head.split('\r\n')[0], path = line.split(' ')[1];
        kaSeen.push(head.toLowerCase());
        const close = /\r\nconnection: *close/i.test(head);
        const c = close ? 'connection: close\r\n' : 'connection: keep-alive\r\n';
        if (path === '/moved') await wr.write(enc.encode(`HTTP/1.1 301 Moved\r\nlocation: /landed\r\ncontent-length: 5\r\n${c}\r\nmoved`));
        else if (path === '/stream') {
          await wr.write(enc.encode(`HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n${c}\r\n`));
          const chunk = enc.encode(`1000\r\n${'x'.repeat(4096)}\r\n`);
          try { for (;;) { await wr.write(chunk); await new Promise((r) => setTimeout(r, 20)); } } catch {}
          return;
        } else await wr.write(enc.encode(`HTTP/1.1 200 OK\r\ncontent-length: ${line.length}\r\n${c}\r\n${line}`));
        if (close) { await wr.close().catch(() => {}); return; }
      }
    })(value).catch(() => {});
  }
})();
const K = `http://127.0.0.1:${k.localPort}`;

let failed = 0;
const within = (p, ms) => Promise.race([p, new Promise((_, r) => setTimeout(() => r(new Error(`timed out after ${ms / 1000}s`)), ms))]);
// fn returns null when fine, or what was wrong
async function check(name, fn, ms = 8000) {
  let problem;
  try { problem = await within(fn(), ms); } catch (e) { problem = 'threw ' + e?.message; }
  if (problem) failed++;
  console.log(`${problem ? 'FAIL' : 'ok  '} ${name}${problem ? '\n     !! ' + problem : ''}`);
}
const last = () => seen[seen.length - 1];
const rejects = (f, re) => f().then(() => 'resolved', (e) => (re.test(String(e?.message)) ? null : 'rejected with: ' + e?.message));
const expect = (got, want) => (got === want ? null : `got ${JSON.stringify(got)}, wanted ${JSON.stringify(want)}`);
const CRED = { authorization: 'Bearer s3cret', cookie: 'a=b', 'proxy-authorization': 'x', 'x-keep': '1' };
const leaked = (r) => ['authorization:', 'cookie:', 'proxy-authorization:'].filter((h) => r.head.includes(h));

console.log(`tjs ${tjs.version}, fetch is ${fetch.name}\n`);

console.log('-- the wire');
await check('root path goes out as /', async () => { await fetch(A + '/'); return expect(last().line, 'GET / HTTP/1.1'); });
await check('pathless url goes out as /', async () => { await fetch(A); return expect(last().line, 'GET / HTTP/1.1'); });
await check('POST to root path, small body', async () => {
  const r = await fetch(A + '/', { method: 'POST', body: '{"a":1}' });
  return expect(await r.text(), 'POST / HTTP/1.1|7');
});
await check('redirect onto a root path', async () => { await fetch(A + '/toroot'); return expect(last().line, 'GET / HTTP/1.1'); });
await check('array headers sent once, as themselves', async () => {
  await fetch(A + '/h', { headers: [['x-a', '1']] });
  return last().head.includes('length: ') && !last().head.includes('content-length') ? 'sent the array\'s own properties'
    : last().head.includes('x-a: 1') ? null : 'x-a missing';
});
await check('CR/LF in a header value rejected', () => rejects(() => fetch(A + '/h', { headers: { 'x-a': 'v\r\nInjected: yes' } }), /header/i));
await check('NUL in a header value rejected', () => rejects(() => fetch(A + '/h', { headers: { 'x-a': 'v\0z' } }), /header/i));
await check('bad header name rejected', () => rejects(() => fetch(A + '/h', { headers: { 'a:b': '1' } }), /header/i));

console.log('\n-- redirect rules (bridge.js)');
await check('cross-origin 302 drops credentials', async () => {
  const r = await fetch(A + '/cross', { headers: CRED });
  return (r.redirected !== true && 'redirected not set') || (leaked(last()).length ? 'leaked ' + leaked(last()) : null)
    || (last().head.includes('x-keep: 1') ? null : 'dropped x-keep too');
});
await check('cross-origin 307 keeps the body, drops credentials', async () => {
  await fetch(A + '/cross307', { method: 'POST', body: 'hello', headers: CRED });
  return expect(last().body, 'hello') || (leaked(last()).length ? 'leaked ' + leaked(last()) : null);
});
await check('same-origin redirect keeps credentials', async () => {
  await fetch(A + '/same', { headers: CRED });
  return leaked(last()).length === 3 ? null : 'lost some: ' + leaked(last());
});
await check('303 POST becomes GET without body headers', async () => {
  await fetch(A + '/p303', { method: 'POST', body: 'hello', headers: { 'content-type': 'x/y' } });
  return expect(last().line, 'GET /landed HTTP/1.1') || (last().head.includes('content-type') ? 'kept content-type' : null);
});
await check('301 POST becomes GET', async () => { await fetch(A + '/p301', { method: 'POST', body: 'hello' }); return expect(last().line, 'GET /landed HTTP/1.1'); });
await check('308 keeps POST and body', async () => { await fetch(A + '/p308', { method: 'POST', body: 'hello' }); return expect(last().body, 'hello'); });
await check('redirect to file:// rejects, process survives', () => rejects(() => fetch(A + '/tofile'), /non-http/));
await check('redirect loop rejects', () => rejects(() => fetch(A + '/loop'), /too many/));
await check('redirect: "error" rejects', () => rejects(() => fetch(A + '/same', { redirect: 'error' }), /redirected/));
await check('redirect: "manual" returns the 3xx', async () => {
  const r = await fetch(A + '/same', { redirect: 'manual' });
  return expect(r.status, 302) || expect(r.headers.get('location'), '/landed');
});

console.log('\n-- keep-alive servers: one fetch must not break the next (bridge.js)');
const landed = 'GET /landed HTTP/1.1';
const openStream = async (signal) => {
  const r = await fetch(K + '/stream', { signal });
  const rd = r.body.getReader();
  await rd.read();
  return rd;
};
await check('a plain fetch leaves the pool', async () => {
  await fetch(K + '/landed');
  return kaSeen.at(-1).includes('connection: close') ? null : 'no connection: close on the wire';
});
await check('same-origin redirect', async () => expect(await (await fetch(K + '/moved')).text(), landed));
await check('redirect: "manual", cancel the 3xx, then fetch', async () => {
  const r = await fetch(K + '/moved', { redirect: 'manual' });
  await r.body?.cancel();
  return expect(await (await fetch(K + '/landed')).text(), landed);
});
await check('fetch straight after reader.cancel()', async () => {
  await (await openStream()).cancel();
  return expect(await (await fetch(K + '/landed')).text(), landed);
});
await check('fetch straight after abort()', async () => {
  const ac = new AbortController();
  await openStream(ac.signal);
  ac.abort();
  return expect(await (await fetch(K + '/landed')).text(), landed);
});
await check('fetch while a stream to that origin is open', async () => {
  const ac = new AbortController();
  await openStream(ac.signal);
  try { return expect(await within(fetch(K + '/landed').then((r) => r.text()), 4000), landed); } finally { ac.abort(); }
});
await check('two streams from one origin at once', async () => {
  const ac = new AbortController();
  try { await openStream(ac.signal); await within(openStream(ac.signal), 4000); return null; } finally { ac.abort(); }
});
await check('8 fetches at once', async () => {
  const got = await Promise.all(Array.from({ length: 8 }, (_, i) => fetch(`${K}/p${i}`).then((r) => r.text())));
  return got.every((t, i) => t === `GET /p${i} HTTP/1.1`) ? null : JSON.stringify(got);
});
await check('asking for keep-alive still reuses a connection', async () => {
  await new Promise((r) => setTimeout(r, 100));
  const headers = { connection: 'keep-alive' };
  await (await fetch(K + '/warm', { headers })).text();
  const before = kaConns.n;
  await (await fetch(K + '/warm', { headers })).text();
  return expect(kaConns.n, before);
});

console.log('\n-- bodies and streams');
await check('Uint8Array body', async () => expect(await (await fetch(A + '/', { method: 'POST', body: new Uint8Array(65536) })).text(), 'POST / HTTP/1.1|65536'));
await check('FormData body', async () => {
  const f = new FormData(); f.append('a', '1');
  await fetch(A + '/fd', { method: 'POST', body: f });
  return last().head.includes('multipart/form-data') ? null : 'not multipart';
});
await check('Request object: body arrives', async () => {
  await fetch(new Request(A + '/req', { method: 'POST', body: 'abc', headers: { 'x-keep': '9' } }));
  return expect(last().body, 'abc') || (last().head.includes('x-keep: 9') ? null : 'lost its header');
});
await check('Request object: redirect rules apply', async () => {
  await fetch(new Request(A + '/cross', { headers: CRED }));
  return leaked(last()).length ? 'leaked ' + leaked(last()) : null;
});
await check('endless body streams, then aborts', async () => {
  const ac = new AbortController();
  const r = await fetch(A + '/stream', { signal: ac.signal });
  const rd = r.body.getReader();
  for (let i = 0; i < 5; i++) await rd.read();
  ac.abort();
  return rd.read().then(({ done }) => (done ? null : rd.read().then(() => null)), (e) => expect(e.name, 'AbortError'));
});
await check('abort before the response head', () => {
  const ac = new AbortController();
  const p = fetch(A + '/hold', { signal: ac.signal });
  setTimeout(() => ac.abort(), 200);
  return p.then(() => 'resolved', (e) => expect(e.name, 'AbortError'));
});

console.log('\n-- processes (txiki#1028, #1164)');
const readAll = async (s) => {
  const r = s.getReader();
  let out = '';
  for (;;) {
    const { value, done } = await r.read();
    if (done) return out;
    out += dec.decode(value, { stream: true });
  }
};
const dir = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-fetch-check-XXXXXX');
await tjs.writeFile(dir + '/cat.js', enc.encode('await tjs.stdin.pipeTo(tjs.stdout);\n'));
await check('several small writes to a child\'s stdin', async () => {
  const p = tjs.spawn([tjs.exePath, 'run', dir + '/cat.js'], { stdin: 'pipe', stdout: 'pipe', stderr: 'ignore' });
  const out = readAll(p.stdout), w = p.stdin.getWriter();
  for (const s of ['abc\n', 'def\n', 'ghi\n']) await w.write(enc.encode(s));
  await w.close();
  const got = await out;
  await p.wait();
  return expect(got, 'abc\ndef\nghi\n');
});
await check('non-ASCII script path and argument', async () => {
  // No single ANSI code page holds all of these, so without #1164 Windows
  // mangles them on any locale.
  const name = 'ünïcödé-中文-русский-😀';
  const sep = IS_WIN ? '\\' : '/';
  const sub = dir + sep + name;
  await tjs.makeDir(sub);
  await tjs.writeFile(sub + sep + 'a.js', enc.encode('console.log(JSON.stringify(tjs.args[tjs.args.length - 1]));\n'));
  const p = tjs.spawn([tjs.exePath, 'run', sub + sep + 'a.js', name], { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe' });
  const [out, err] = await Promise.all([readAll(p.stdout), readAll(p.stderr)]);
  await p.wait();
  return expect(out.trim(), JSON.stringify(name)) && `${out.trim()} ${err.trim()}`;
});

console.log('\n-- curl fallback: only when no response existed, and only GET and HEAD');
const countOf = (path) => seen.filter((r) => r.line.split(' ')[1] === path).length;
await check('GET the runtime fails is answered by curl, headers kept', async () => {
  const r = await fetch(A + '/nativedrop/ok', { headers: { 'x-keep': '1' } });
  const text = await r.text();
  return expect(r.status, 200) || expect(text, 'GET /nativedrop/ok HTTP/1.1|0')
    || expect(r.url, A + '/nativedrop/ok')
    || (last().head.includes('x-keep: 1') ? null : 'lost its header')
    || (last().head.includes('pragma:') ? 'the last attempt was not curl' : null);
});
await check('quotes, backslashes, empty and very long headers reach curl\'s request intact', async () => {
  // Longer than a pipe holds, so curl gets it over several reads.
  const long = 'z'.repeat(90000);
  await (await fetch(A + '/nativedrop/ok?q="a\\b"', { headers: {
    'x-q': 'a"b\\c\\\\d\\n', 'x-hash': '# not a comment', 'x-empty': '', 'x-long': long } })).text();
  const h = last().head.split('\r\n');
  for (const want of ['x-q: a"b\\c\\\\d\\n', 'x-hash: # not a comment', 'x-long: ' + long])
    if (!h.includes(want)) return 'missing ' + want.slice(0, 40);
  return h.some((l) => /^x-empty: *$/.test(l)) ? null : 'missing x-empty';
});
await check('HEAD falls back too', async () => {
  const r = await fetch(A + '/nativedrop/ok', { method: 'HEAD' });
  return expect(r.status, 200) || expect(last().line, 'HEAD /nativedrop/ok HTTP/1.1');
});
await check('an HTTP error through curl stays an error', async () => {
  const r = await fetch(A + '/nativedrop/404');
  return expect(r.status, 404) || expect(await r.text(), 'nope');
});
await check('a redirect through curl follows the same rules', async () => {
  const r = await fetch(A + '/nativedrop/redirect');
  return expect(last().line.split(' ')[1], '/landed') || expect(r.status, 200) || expect(r.redirected, true);
});
await check('a stream through curl stays live and cancels', async () => {
  const r = await fetch(A + '/nativedrop/stream');
  const rd = r.body.getReader();
  const { value } = await rd.read();
  await rd.cancel();
  return value?.length ? null : 'no first chunk';
});
await check('curl takes [] and {} in a URL literally', async () => {
  const before = seen.length;
  await (await fetch(A + '/nativedrop/ok?a=[1-3]&b={x,y}')).text();
  const sent = seen.slice(before).filter((r) => !r.head.includes('pragma:'));
  return expect(sent.length, 1) || expect(sent[0].line.split(' ')[1], '/nativedrop/ok?a=[1-3]&b={x,y}');
});
await check('curl parses a server\'s bare LF headers', async () => {
  const r = await fetch(A + '/nativedrop/lf');
  return expect(r.headers.get('x-lf'), '1') || expect(await r.text(), 'body');
});
await check('an invalid header name through curl rejects, or is dropped', async () => {
  const r = await fetch(A + '/nativedrop/badname').catch((e) => e);
  return r instanceof Error || r.status === 200 ? null : 'neither';
});
await check('endless headers through curl stop at the limit', async () => {
  const err = await fetch(A + '/nativedrop/endless').then(() => null, (e) => e);
  return err ? null : 'it resolved';
}, 20000);
await check('curl ignores ~/.curlrc', async () => {
  await tjs.writeFile(dir + '/.curlrc', enc.encode('header = "x-from-curlrc: 1"\n'));
  await tjs.writeFile(dir + '/_curlrc', enc.encode('header = "x-from-curlrc: 1"\n'));
  // Backslashes on Windows: tjs can't resolve bridge.js's own relative imports otherwise.
  const bridge = new URL('../../runtime/bridge.js', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')
    .replace(/\//g, IS_WIN ? '\\' : '/');
  await tjs.writeFile(dir + '/rc.js', enc.encode(`await import(${JSON.stringify(bridge)});
await (await fetch('${A}/nativedrop/rc')).text();
tjs.exit(0);
`));
  const p = tjs.spawn([tjs.exePath, 'run', dir + '/rc.js'], {
    env: { ...tjs.env, HOME: dir, USERPROFILE: dir, CURL_HOME: dir }, stdin: 'ignore', stdout: 'ignore', stderr: 'ignore',
  });
  await p.wait();
  return expect(last().line, 'GET /nativedrop/rc HTTP/1.1')
    || (last().head.includes('x-from-curlrc') ? 'read the file' : null);
}, 15000);
// The headers can hold a token, and nothing runs after an exit to clean up.
async function leftBehind(script) {
  const tmp = await tjs.makeTempDir(tjs.tmpDir + '/tinyjs-fetch-leak-XXXXXX');
  const bridge = new URL('../../runtime/bridge.js', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')
    .replace(/\//g, IS_WIN ? '\\' : '/');
  await tjs.writeFile(tmp + '/l.js', enc.encode(`await import(${JSON.stringify(bridge)});\n${script}`));
  const p = tjs.spawn([tjs.exePath, 'run', tmp + '/l.js'], {
    env: { ...tjs.env, TMPDIR: tmp, TMP: tmp, TEMP: tmp }, stdin: 'ignore', stdout: 'ignore', stderr: 'ignore',
  });
  await p.wait();
  const left = [];
  const d = await tjs.readDir(tmp);
  for await (const e of d) if (e.name !== 'l.js') left.push(e.name);
  await tjs.remove(tmp, { recursive: true }).catch(() => {});
  return left.length ? 'left ' + left : null;
}
await check('both failing, then an exit at once, leaves no file behind', () => leftBehind(`
await fetch('${A}/dropall', { headers: { authorization: 'Bearer x' } }).catch(() => {});
tjs.exit(0);
`), 15000);
await check('an exit while curl waits for an answer leaves no file behind', async () => {
  const reached = () => seen.some((r) => r.line.startsWith('GET /nativedrop/hold ') && !r.head.includes('pragma:'));
  const left = await leftBehind(`
fetch('${A}/nativedrop/hold', { headers: { authorization: 'Bearer x' } }).catch(() => {});
setTimeout(() => tjs.exit(0), 2500);
`);
  return left || (reached() ? null : 'curl never got to the server');
}, 15000);
// Where the OS can tie curl to its parent (bridge.js, curlPrefix), no JS is needed.
if (tjs.env.OS !== 'Windows_NT' && /linux/i.test(navigator.platform)) {
  await check('a runtime that dies while curl waits takes curl with it', async () => {
    const from = seen.length;
    await leftBehind(`
fetch('${A}/nativedrop/hold').catch(() => {});
setTimeout(() => tjs.kill(tjs.pid, 'SIGKILL'), 2500);
`);
    const rec = seen.slice(from).find((r) => r.line.startsWith('GET /nativedrop/hold ') && !r.head.includes('pragma:'));
    if (!rec) return 'curl never got to the server';
    for (let i = 0; i < 40 && !rec.gone; i++) await new Promise((r) => setTimeout(r, 50));
    return rec.gone ? null : 'curl is still connected';
  }, 15000);
}
await check('POST is not sent a second time', async () => {
  const before = countOf('/dropall');
  const err = await fetch(A + '/dropall', { method: 'POST', body: 'x' }).then(() => null, (e) => e);
  return (err ? null : 'it resolved') || expect(countOf('/dropall') - before, 1);
});
await check('an abort is not retried', async () => {
  const before = countOf('/hold');
  const ac = new AbortController();
  setTimeout(() => ac.abort(), 200);
  const err = await fetch(A + '/hold', { signal: ac.signal }).then(() => null, (e) => e);
  return (err ? null : 'it resolved') || expect(countOf('/hold') - before, 1);
});
await check('both failing reports the runtime\'s error, not curl\'s', async () => {
  const before = countOf('/dropall');
  const err = await fetch(A + '/dropall').then(() => null, (e) => e);
  if (!err) return 'it resolved';
  return expect(countOf('/dropall') - before, 2) || (/curl/.test(err.message) ? err.message : null);
});
// Windows runs System32's curl.exe by full path, whatever PATH says.
if (!IS_WIN) await check('no curl on PATH: the runtime\'s error, nothing else breaks', async () => {
  const bridge = new URL('../../runtime/bridge.js', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1');
  await tjs.writeFile(dir + '/nc.js', enc.encode(`await import(${JSON.stringify(bridge)});
const e = await fetch('${A}/nativedrop/ok').then(() => null, (x) => x);
console.log(e ? 'rejected' : 'resolved');
tjs.exit(0);
`));
  const p = tjs.spawn([tjs.exePath, 'run', dir + '/nc.js'], {
    env: { ...tjs.env, PATH: dir, Path: dir }, stdin: 'ignore', stdout: 'pipe', stderr: 'pipe',
  });
  const [out] = await Promise.all([readAll(p.stdout), readAll(p.stderr)]);
  await p.wait();
  return expect(out.trim(), 'rejected');
}, 15000);

// A CONNECT proxy, for curl's -i: it prints the proxy's own reply ahead of the
// response unless told not to. A child process, since the proxy comes from its env.
const proxySeen = [];
const proxy = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
const pipeTo = async (rd, wr) => { for (;;) { const { value, done } = await rd.read(); if (done) return; await wr.write(value); } };
(async () => {
  const accept = proxy.readable.getReader();
  for (;;) {
    const { value, done } = await accept.read();
    if (done) break;
    (async (conn) => {
      const { readable, writable } = await conn.opened;
      const rd = readable.getReader(), wr = writable.getWriter();
      let text = '';
      while (!text.includes('\r\n\r\n')) {
        const r = await rd.read();
        if (r.done) return;
        text += dec.decode(r.value);
      }
      const target = text.split(' ')[1];
      proxySeen.push(target);
      const [host, port] = target.split(':');
      if (host === 'proxy-denied.invalid') {
        await wr.write(enc.encode('HTTP/1.1 403 Forbidden\r\ncontent-length: 0\r\nconnection: close\r\n\r\n'));
        await wr.close().catch(() => {});
        return;
      }
      const up = await (await tjs.connect('tcp', host, +port)).opened;
      await wr.write(enc.encode('HTTP/1.1 200 Connection established\r\n\r\n'));
      await Promise.race([pipeTo(rd, up.writable.getWriter()), pipeTo(up.readable.getReader(), wr)]);
    })(value).catch(() => {});
  }
})();
const viaProxy = async (url, method = 'GET') => {
  const bridge = new URL('../../runtime/bridge.js', import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, '$1')
    .replace(/\//g, IS_WIN ? '\\' : '/');
  await tjs.writeFile(dir + '/px.js', enc.encode(`await import(${JSON.stringify(bridge)});
let out;
try {
  const r = await fetch(${JSON.stringify(url)}, { method: ${JSON.stringify(method)} });
  const rd = r.body?.getReader();
  const first = rd ? (await rd.read()).value : null;
  let headers = 0;
  r.headers.forEach(() => { headers++; });
  out = { status: r.status, headers, first: new TextDecoder().decode((first ?? new Uint8Array()).subarray(0, 40)) };
} catch (e) { out = { error: String(e?.message ?? e) }; }
console.log(JSON.stringify(out));
tjs.exit(0);
`));
  const at = `http://127.0.0.1:${proxy.localPort}`;
  const p = tjs.spawn([tjs.exePath, 'run', dir + '/px.js'], {
    env: { ...tjs.env, https_proxy: at, HTTPS_PROXY: at }, stdin: 'ignore', stdout: 'pipe', stderr: 'pipe',
  });
  const [out, err] = await Promise.all([readAll(p.stdout), readAll(p.stderr)]);
  await p.wait();
  try { return JSON.parse(out); } catch { return { error: `no result: ${out} ${err}` }; }
};
await check('a proxy refusing CONNECT is a failure, not its 403', async () => {
  const r = await viaProxy('https://proxy-denied.invalid/');
  if (!proxySeen.includes('proxy-denied.invalid:443')) return 'never reached the proxy';
  return r.error ? null : `resolved: ${JSON.stringify(r)}`;
}, 45000);

if (!offline) {
  console.log('\n-- real hosts: [status, bytes, final url]');
  // This has to be the first real hostname the process looks up. Master after
  // 26.11.0 failed it on a Mac with a link-local resolver (TODO-txiki.md), and
  // everything else here runs too soon after startup to notice.
  await check('first lookup 5 s after the first fetch', async () => {
    await new Promise((r) => setTimeout(r, 5000));
    await (await fetch('https://github.com/robots.txt')).arrayBuffer();
    return null;
  }, 20000);
  // root path on S3/CloudFront, TLS 1.2 ceiling, redirect chains into both,
  // and #1165's Windows connect and h2 cases (literal IP, anchor.fm's 302 over
  // h2, repeated fetches to a front end that PINGs).
  const hosts = [
    ['https://feed.articlesofinterest.club/', 200],
    ['https://feed.proxypodcast.com/', 200],
    ['https://rss.art19.com/the-allusionist', 200],
    ['http://rss.art19.com/the-allusionist', 200],
    ['https://rss.pdrl.fm/4c9e6e/feed.hyperfixedpod.com', 200],
    ['https://anchor.fm/', 200],
    ['https://podcasters.spotify.com/', 200],
    ['http://151.101.2.133/', null],
    ['https://www.cloudflare.com/', 200],
  ];
  for (const [u, want] of hosts) {
    await check(u, async () => {
      const r = await fetch(u);
      const n = (await r.arrayBuffer()).byteLength;
      console.log(`     [${r.status}, ${n}, ${r.url}]`);
      return want === null || r.status === want ? null : `status ${r.status}`;
    }, 30000);
  }
  await check('anchor.fm redirect: "manual" over h2 stays a 302', async () => {
    const r = await fetch('https://anchor.fm/', { redirect: 'manual' });
    await r.arrayBuffer();
    return expect(r.status, 302);
  }, 30000);
  await check('6 fetches in a row to a pooled h2 host', async () => {
    for (let i = 0; i < 6; i++) {
      const t0 = Date.now();
      const r = await fetch('https://www.google.com/');
      await r.arrayBuffer();
      if (Date.now() - t0 > 4000) return `fetch ${i} took ${Date.now() - t0} ms`;
    }
    return null;
  }, 40000);
  // TLS_RSA_* only, which txiki's mbedtls_config.h compiles out: curl is the only
  // way in. A radio station, so a miss may just mean it's down (TODO-txiki.md).
  await check('an RSA-only server, through curl', async () => {
    const r = await fetch('https://wmse.streamguys1.com/', { method: 'HEAD' });
    return r.status > 0 ? null : 'no status';
  }, 45000);
  await check('an RSA-only server through curl and a CONNECT proxy: GET', async () => {
    const r = await viaProxy('https://wmse.streamguys1.com/');
    if (r.error) return r.error;
    return (/^HTTP\//.test(r.first) ? `the response's headers are in the body: ${JSON.stringify(r.first)}` : null)
      || (r.headers ? null : 'no headers: the proxy\'s reply was taken as the response');
  }, 45000);
  await check('an RSA-only server through curl and a CONNECT proxy: HEAD', async () => {
    const r = await viaProxy('https://wmse.streamguys1.com/', 'HEAD');
    return r.error || (r.headers ? null : 'no headers: the proxy\'s reply was taken as the response');
  }, 45000);
  // Each crashed or lost requests when pooled on 26.11.0: google.com aborted the
  // process on Linux once it had learned the origin's h3, and simplecast lost 2
  // of 4 (and took amp down with it).
  await check('4 at once to an h2 + h3 host, 3 rounds', async () => {
    for (let i = 0; i < 3; i++) {
      await Promise.all(Array.from({ length: 4 }, () => fetch('https://www.google.com/').then((r) => r.arrayBuffer())));
    }
    return null;
  }, 40000);
  await check('4 at once to simplecast (20 MB each)', async () => {
    await Promise.all(Array.from({ length: 4 }, () => fetch('https://feeds.simplecast.com/54nAGcIl').then((r) => r.arrayBuffer())));
    return null;
  }, 180000);
}

console.log('\n-- upstream: what native fetch still gets wrong (report only)');
const native = async (expr) => {
  await tjs.writeFile(dir + '/n.js', enc.encode(`const A='${A}';\n${expr}\ntjs.exit(0);\n`));
  const p = tjs.spawn([tjs.exePath, 'run', dir + '/n.js'], { stdin: 'ignore', stdout: 'pipe', stderr: 'pipe' });
  const [out] = await Promise.all([readAll(p.stdout), readAll(p.stderr)]);
  return { code: (await p.wait()).exit_status, out: out.trim() };
};
const crash = await native(`await fetch(A + '/tofile').catch(() => {});`);
console.log(`upstream: redirect to file:// ${crash.code ? 'still kills the process' : 'fixed'}`);
await native(`await fetch(A + '/cross', { headers: { authorization: 'x' } });`);
console.log(`upstream: Authorization across origins ${last().head.includes('authorization:') ? 'still forwarded' : 'fixed'}`);

await tjs.remove(dir, { recursive: true }).catch(() => {});
console.log(failed ? `\n${failed} case(s) FAILED` : '\nall cases passed');
tjs.exit(failed ? 1 : 0);
