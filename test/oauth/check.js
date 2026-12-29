// app.oauth (runtime/oauth.js) against a pretend service, with fetch as the
// browser. The page and the hooks aren't here: run.js signs in with a real app.
//   bin/tjs run test/oauth/check.js
// ci: any
import { createOAuth } from '../../runtime/oauth.js';

const enc = new TextEncoder(), dec = new TextDecoder();
let failed = 0;
// In an app this would reach onError
globalThis.addEventListener('unhandledrejection', (e) => check('nothing fails unseen', false, String(e.reason?.stack ?? e.reason)));
const check = (what, ok, extra) => { if (!ok) failed++; console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : ' ' + JSON.stringify(extra)}`); };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (test, ms = 5000) => { for (const t = Date.now(); Date.now() - t < ms;) { const v = await test(); if (v) return v; await sleep(10); } return null; };
const caught = (p) => p.then((v) => ({ ok: v }), (e) => e);
const b64u = (b) => btoa(String.fromCharCode(...b)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');

// ── the service ──────────────────────────────────────────────────────────────
let answers = [], asked = [];   // [status, body, headers, wait]
const tokenServer = await (await tjs.listen('tcp', '127.0.0.1', 0)).opened;
(async () => {
  for (const r = tokenServer.readable.getReader(); ;) {
    const { value: c, done } = await r.read();
    if (done) return;
    (async () => {
      const { readable, writable } = await c.opened;
      let text = '';
      for (const rd = readable.getReader(); ;) {
        const { value, done } = await rd.read();
        if (done) return;
        text += dec.decode(value, { stream: true });
        const [head, body] = text.split('\r\n\r\n');
        if (body !== undefined && body.length >= Number(/content-length: *(\d+)/i.exec(head)?.[1] ?? 0)) {
          asked.push({ line: head.split('\r\n')[0], head, form: Object.fromEntries(new URLSearchParams(body)) });
          break;
        }
      }
      const [status, body, headers = '', wait = 0] = answers.shift() ?? [500, 'nothing planned'];
      await sleep(wait);
      const bytes = enc.encode(typeof body === 'string' ? body : JSON.stringify(body));
      const w = writable.getWriter();
      await w.write(enc.encode(`HTTP/1.1 ${status} X\r\n${headers}content-length: ${bytes.length}\r\nconnection: close\r\n\r\n`));
      await w.write(bytes); await w.close();
    })().catch(() => {});
  }
})();
const S = `http://127.0.0.1:${tokenServer.localPort}`;
const base = { authorizeUrl: 'https://login.example/auth?tenant=a%20b', tokenUrl: S + '/token', clientId: 'client 1' };
const GOOD = { access_token: 'AT', refresh_token: 'RT', expires_in: 3600, token_type: 'Bearer', scope: 'a b', id_token: 'ID' };

// ── the app ──────────────────────────────────────────────────────────────────
let opened = [];
const make = (o) => createOAuth({ title: 'My <App>', openUrl: async (u) => { opened.push(new URL(u)); }, ...o });
const oauth = make();
const next = async () => { const u = await until(() => opened.shift()); return { q: u.searchParams, url: u, to: u.searchParams.get('redirect_uri'), state: u.searchParams.get('state') }; };
const visit = async (u) => { try { const r = await fetch(u); return { status: r.status, text: await r.text(), headers: r.headers }; } catch (e) { return { status: 0, text: String(e) }; } };
// A connection of its own: fetch sends a second request to one server after the first
const visitRaw = async (u) => {
  const { hostname, port, pathname, search } = new URL(u);
  const { readable, writable } = await (await tjs.connect('tcp', hostname, Number(port))).opened;
  await writable.getWriter().write(enc.encode(`GET ${pathname}${search} HTTP/1.1\r\nhost: x\r\n\r\n`));
  let text = '';
  for (const rd = readable.getReader(); ;) { const { value, done } = await rd.read(); if (done) break; text += dec.decode(value, { stream: true }); }
  return { status: Number(text.split(' ')[1]), text };
};
const back = (a, q) => visit(`${a.to}${/:\d+$/.test(a.to) ? '/' : ''}?${new URLSearchParams({ state: a.state, ...q })}`);

{
  answers = [[200, GOOD]]; asked = [];
  const p = caught(oauth.signIn({ ...base, scopes: ['a', 'b'], params: { prompt: 'consent', state: 'mine', redirect_uri: 'https://evil.example' } }));
  const a = await next();
  check('the browser gets the address, with everything in it', a.url.origin === 'https://login.example' && a.q.get('tenant') === 'a b' && a.q.get('client_id') === 'client 1'
    && a.q.get('response_type') === 'code' && a.q.get('scope') === 'a b' && a.q.get('prompt') === 'consent' && a.q.get('code_challenge_method') === 'S256', a.url.href);
  check('  back to a free port on this computer', /^http:\/\/127\.0\.0\.1:\d+$/.test(a.to), a.to);
  check("  params can't replace what keeps it safe", a.state.length === 43 && a.q.getAll('state').length === 1, a.state);
  check('  another address there: 404', (await visit(a.to + '/favicon.ico')).status === 404);
  check('  a wrong state: refused', (await back(a, { state: 'x', code: 'bad' })).status === 400);
  check('  no state: refused', (await visit(a.to + '/?code=bad')).status === 400);
  check('  a wrong state with an error: refused', (await back(a, { state: 'x', error: 'access_denied' })).status === 400);
  check('  and none of them ended it or reached the server', asked.length === 0);
  // Browsers open a connection early and leave it. And one that sends junk
  const port = Number(new URL(a.to).port);
  const idle = await tjs.connect('tcp', '127.0.0.1', port); await idle.opened;
  const junk = await (await tjs.connect('tcp', '127.0.0.1', port)).opened;
  await junk.writable.getWriter().write(new Uint8Array([71, 0xe2, 0x82]));
  const code = 'c/o+d e%é=&';
  const tab = await back(a, { code });
  const r = await p, f = asked[0]?.form ?? {};
  check('the right one signs in', r.ok?.accessToken === 'AT' && r.ok.refreshToken === 'RT' && r.ok.idToken === 'ID' && r.ok.scope === 'a b' && r.ok.tokenType === 'Bearer'
    && Math.abs(r.ok.expiresAt - Date.now() - 3600000) < 10000 && r.ok.raw.expires_in === 3600, r);
  check('  the code arrives as it was', f.code === code && f.grant_type === 'authorization_code' && f.redirect_uri === a.to && f.client_id === 'client 1' && !('client_secret' in f), f);
  const hash = b64u(new Uint8Array(await crypto.subtle.digest('SHA-256', enc.encode(f.code_verifier ?? ''))));
  check('  with the PKCE verifier for the challenge', hash === a.q.get('code_challenge') && f.code_verifier.length === 43);
  check('  the tab says so, with the title escaped', tab.status === 200 && tab.text.includes("You&#39;re signed in") && tab.text.includes('My &#60;App&#62;') && !tab.text.includes('<App>'), tab.text);
  check('  and may load nothing', tab.headers.get('content-security-policy')?.startsWith("default-src 'none'") && tab.headers.get('cache-control') === 'no-store');
  check('  the port is closed', (await visit(a.to)).status === 0);
}
{
  const p = caught(oauth.signIn(base)), a = await next();
  const tab = await back(a, { error: 'access_denied', error_description: 'The user\nsaid no' });
  const e = await p;
  check('the user says no: access_denied', e.code === 'access_denied' && e.message === 'access_denied: The user said no' && tab.text.includes('Sign-in didn&#39;t finish'), { e: e.message, tab: tab.text });
}
{
  const p = caught(oauth.signIn(base)), a = await next();
  await visit(a.to + '/?error=server_error');
  check('an error without a state ends it too', (await p).code === 'server_error');
}
{
  const p = caught(oauth.signIn({ ...base, timeout: 300 })), a = await next();
  const e = await p;
  check('nobody comes back: timeout, and the port is closed', e.code === 'timeout' && (await visit(a.to)).status === 0, e.message);
}
{
  const p = caught(oauth.signIn(base)), a = await next();
  check('cancel()', (await oauth.cancel()) === true && (await p).code === 'cancelled' && (await oauth.cancel()) === false && (await visit(a.to)).status === 0);
}
{
  // Which port is free? Ask for one, then use it as a fixed one.
  const l = await tjs.listen('tcp', '127.0.0.1', 0), { localPort } = await l.opened; l.close();
  const o = { ...base, redirect: `http://127.0.0.1:${localPort}/cb` };
  const one = caught(oauth.signIn(o)), a = await next();
  answers = [[200, GOOD, '', 300], [200, { ...GOOD, access_token: 'AT2' }]];
  const two = caught(oauth.signIn(o)), b = await next();
  check('a fixed address; a second try replaces the first on the same port', a.to === o.redirect && b.to === o.redirect && (await one).code === 'cancelled', [a.to, b.to]);
  const old = await back(a, { code: 'x' });
  check('  the old tab is told', old.status === 400 && old.text.includes('This sign-in is over'), old.text);
  const tab = back(b, { code: 'x' }), again = visitRaw(`${b.to}?code=x&state=${b.state}`);
  await sleep(100);
  const [t1, t2, r2] = await Promise.all([tab, again, two]);
  check('  a reloaded tab gets an answer too', t1.status === 200 && t2.status === 200 && r2.ok?.accessToken === 'AT', [t1, t2, r2.message ?? r2]);
  const busy = await tjs.listen('tcp', '127.0.0.1', localPort); await busy.opened;
  const e = await caught(oauth.signIn(o));
  check('  taken by another program: says so', e.code === 'port' && e.message.includes(String(localPort)) && opened.length === 0, e.message);
  busy.close(); answers = [];
}
{
  answers = [[200, GOOD, '', 400]];
  const p = caught(oauth.signIn(base)), a = await next();
  const tab = back(a, { code: 'x' });
  await until(() => asked.at(-1)?.form.redirect_uri === a.to);
  oauth.cancel();
  check('cancelled while the server answers: no tokens', (await p).code === 'cancelled' && (await tab).text.includes('Sign-in didn&#39;t finish'));
}
{
  answers = [[200, GOOD]];
  const p = caught(oauth.signIn({ ...base, redirect: 'http://localhost/a/b', page: { done: 'Fertig <b>' } })), a = await next();
  const tab = await back(a, { code: 'x' });
  check('localhost with a path, and your own words', /^http:\/\/localhost:\d+\/a\/b$/.test(a.to) && !!(await p).ok && tab.text.includes('Fertig &#60;b&#62;'), a.to);
}

// ── answers from the token server ────────────────────────────────────────────
async function answered(answer, opts = {}) {
  answers = [answer]; asked = [];
  const p = caught(oauth.signIn({ ...base, ...opts })), a = await next();
  await back(a, { code: 'x' });
  return p;
}
{
  const r = await answered([200, 'access_token=AT&scope=repo%2Cgist&token_type=bearer'], { clientSecret: 's&1', tokenParams: { audience: 'x', code: 'mine' } });
  const f = asked[0].form;
  check('a form instead of JSON', r.ok?.accessToken === 'AT' && r.ok.scope === 'repo,gist' && r.ok.expiresAt === null && r.ok.refreshToken === null, r);
  check('  client secret and extra fields', f.client_secret === 's&1' && f.audience === 'x' && f.code === 'x' && /accept: application\/json/i.test(asked[0].head), f);
  await answered([200, GOOD], { clientSecret: 'p:ä', basicAuth: true });
  check('basicAuth', asked[0].head.includes('Basic ' + btoa('client+1:p%3A%C3%A4')) && !('client_id' in asked[0].form) && !('client_secret' in asked[0].form), asked[0].head);
}
for (const [what, answer, code, message] of [
  ['an error with status 400', [400, { error: 'invalid_grant', error_description: 'Bad code' }], 'invalid_grant', 'invalid_grant: Bad code'],
  ["GitHub's errors, with a 200", [200, { error: 'bad_verification_code' }], 'bad_verification_code', 'bad_verification_code'],
  ['an error that is an object', [400, { error: { message: 'No such app', code: 1 } }], 'http_400', 'http_400: No such app'],
  ['a page instead of an answer', [502, '<html>Bad gateway'], 'http_502', "http_502: the token server's answer isn't JSON"],
  ['no token', [200, { ok: true }], 'http_200', 'http_200: no access_token in the answer'],
  ['a redirect: not followed', [307, '', `location: ${S}/elsewhere\r\n`], 'network'],
]) {
  const e = await answered(answer);
  check(what, e.code === code && (!message || e.message === message) && asked.length === 1, [e.code, e.message, asked.length]);
}

// ── refresh ──────────────────────────────────────────────────────────────────
{
  answers = [[200, { access_token: 'A2', expires_in: '60' }, '', 100]]; asked = [];
  const o = { tokenUrl: base.tokenUrl, clientId: 'c' };
  const [a, b] = await Promise.all([oauth.refresh(o, 'RT'), oauth.refresh(o, 'RT')]);
  check('two refreshes at once: one request', asked.length === 1 && a.accessToken === 'A2' && b.accessToken === 'A2' && asked[0].form.grant_type === 'refresh_token' && asked[0].form.refresh_token === 'RT', asked);
  check('  no new refresh token: the old one stays', a.refreshToken === 'RT' && a.expiresAt > Date.now() + 50000, a);
  answers = [[200, GOOD], [400, { error: 'invalid_grant' }]];
  check('  a new one replaces it', (await oauth.refresh(o, 'old')).refreshToken === 'RT');
  check('  no longer good: invalid_grant', (await caught(oauth.refresh(o, 'old'))).code === 'invalid_grant');
  check('  no connection: network', (await caught(oauth.refresh({ ...o, tokenUrl: 'http://127.0.0.1:9/token' }, 'RT'))).code === 'network');
}

// ── the app's own scheme ─────────────────────────────────────────────────────
{
  const app = make({ schemes: ['MyApp', 'com.example.app'] });
  answers = [[200, GOOD], [200, GOOD]];
  const p = caught(app.signIn({ ...base, redirect: 'myapp://auth' })), a = await next();
  check('myapp://auth', a.to === 'myapp://auth', a.to);
  check("  other links aren't taken", ![`myapp://other?state=${a.state}&code=x`, 'myapp://auth?code=x&state=y', 'myapp://auth', 'nonsense'].some(app.takesUrl));
  check('  the right one is', app.takesUrl(`MYAPP://auth/?code=x%2Fy&state=${a.state}#_`) && !!(await p).ok && asked.at(-1).form.code === 'x/y' && asked.at(-1).form.redirect_uri === 'myapp://auth');
  check('  once', !app.takesUrl(`myapp://auth?code=x&state=${a.state}`));
  const p2 = caught(app.signIn({ ...base, redirect: 'com.example.app:/back' })), b = await next();
  check('com.example.app:/back', app.takesUrl(`com.example.app:/back?code=x&state=${b.state}`) && !!(await p2).ok);
}

// ── mistakes ─────────────────────────────────────────────────────────────────
for (const [what, o, want, app = oauth] of [
  ['no tokenUrl', { tokenUrl: undefined }, 'tokenUrl is missing'],
  ['http to a server', { tokenUrl: 'http://example.com/token' }, 'tokenUrl has to be https'],
  ['not a web address', { authorizeUrl: 'file:///etc/passwd' }, 'authorizeUrl has to be https'],
  ['a redirect to a website', { redirect: 'https://example.com/cb' }, 'redirect has to be'],
  ['  or to a lookalike', { redirect: 'http://127.0.0.1.example.com/' }, 'redirect has to be'],
  ["a scheme that isn't the app's", { redirect: 'other://x' }, 'Add "urlScheme": "other"'],
  ["a copy that links don't open", { redirect: 'myapp://x' }, 'links only open a built app', make({ schemes: ['myapp'], noLinks: 'only open a built app' })],
]) {
  const e = await caught(app.signIn({ ...base, ...o }));
  check(what, e instanceof TypeError && e.message.includes(want) && opened.length === 0, e.message);
}
check('no options', (await caught(oauth.signIn())) instanceof TypeError && (await caught(oauth.refresh(base))) instanceof TypeError);
console.log(failed ? `${failed} FAILED` : 'all passed');
tjs.exit(failed ? 1 : 0);
