// app.oauth / tiny.app.oauth: sign in to a service with OAuth 2.0, in the
// user's own browser. Google and others refuse an app's window (RFC 8252 says
// never to use one). Authorization code with PKCE; the browser comes back to a
// port on this computer that's open only meanwhile, or to the app's own scheme.
//
// Nothing is stored here. Tokens go to the caller, who keeps them in secrets.
//
// The port is a plain socket, not tjs.serve: that one shares a port with a
// second server without complaint, still answers after close(), and hands over
// the URL already decoded.
const enc = new TextEncoder();
const LOOPBACK = /^http:\/\/(127\.0\.0\.1|localhost|\[::1\])(?::(\d{1,5}))?(\/[^?#\s]*)?$/i;
const MAX_REQUEST = 64 * 1024;   // localhost cookies of other apps come along
const base64url = (bytes) => btoa(String.fromCharCode(...bytes)).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
const random = () => base64url(crypto.getRandomValues(new Uint8Array(32)));
const clean = (s) => String(s ?? '').replace(/[\x00-\x1f\x7f]+/g, ' ').trim().slice(0, 500);
const html = (s) => String(s).replace(/[&<>"']/g, (c) => `&#${c.charCodeAt(0)};`);

// The code comes first in the message: a page only gets the message.
function fail(code, message = '') {
  const e = new Error(code + (message ? ': ' + message : ''));
  e.name = 'OAuthError';
  e.code = code;
  return e;
}

// https, or http to this computer (a server under development).
function serverUrl(value, name) {
  let u;
  try { u = new URL(String(value ?? '')); } catch { throw new TypeError(`oauth: ${name} isn't a URL`); }
  if (u.protocol !== 'https:' && !(u.protocol === 'http:' && /^(127\.0\.0\.1|localhost|\[::1\])$/i.test(u.hostname))) {
    throw new TypeError(`oauth: ${name} has to be https`);
  }
  return u;
}
function options(o, names) {
  if (o === null || typeof o !== 'object') throw new TypeError('oauth: options must be an object');
  for (const n of names) if (!o[n]) throw new TypeError(`oauth: ${n} is missing`);
  return o;
}

// The token endpoint. Its answer, or a failure whose code is the server's own.
async function askServer(o, fields) {
  const url = serverUrl(o.tokenUrl, 'tokenUrl');
  const headers = { accept: 'application/json', 'content-type': 'application/x-www-form-urlencoded' };
  const body = new URLSearchParams({ ...o.tokenParams, ...fields });
  if (o.basicAuth) {
    const part = (s) => new URLSearchParams({ s: s ?? '' }).toString().slice(2);
    headers.authorization = 'Basic ' + btoa(`${part(o.clientId)}:${part(o.clientSecret)}`);
  } else {
    body.set('client_id', o.clientId);
    if (o.clientSecret) body.set('client_secret', o.clientSecret);
  }
  let res, text;
  try {
    // A redirect would take the code and the secret somewhere else
    res = await fetch(url.href, { method: 'POST', headers, body: body.toString(), redirect: 'error', signal: AbortSignal.timeout(30000) });
    text = await res.text();
  } catch (e) { throw fail('network', clean(e?.message ?? e)); }
  let raw = null;
  try { raw = JSON.parse(text); } catch {
    if (/^[\w.-]+=/.test(text)) raw = Object.fromEntries(new URLSearchParams(text));
  }
  if (raw === null || typeof raw !== 'object') throw fail('http_' + res.status, "the token server's answer isn't JSON");
  if (raw.error || !res.ok) {   // GitHub sends errors with a 200
    const own = typeof raw.error === 'string' && /^[\w.-]{1,64}$/.test(raw.error);
    throw fail(own ? raw.error : 'http_' + res.status, clean(raw.error_description ?? raw.error?.message ?? raw.message));
  }
  if (typeof raw.access_token !== 'string' || !raw.access_token) throw fail('http_' + res.status, 'no access_token in the answer');
  const seconds = raw.expires_in == null || raw.expires_in === '' ? NaN : Number(raw.expires_in);
  const text1 = (v) => (typeof v === 'string' && v ? v : null);
  return {
    accessToken: raw.access_token, refreshToken: text1(raw.refresh_token), idToken: text1(raw.id_token),
    expiresAt: Number.isFinite(seconds) ? Date.now() + seconds * 1000 : null,
    scope: text1(raw.scope), tokenType: text1(raw.token_type) ?? 'Bearer', raw,
  };
}

const page = (title, text) => `<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width"><title>${html(title)}</title>
<style>:root{color-scheme:light dark}body{font:17px/1.5 system-ui,sans-serif;display:grid;place-content:center;min-height:90vh;margin:0;padding:0 24px;text-align:center}h1{font-size:22px;margin:0 0 4px}p{margin:0;max-width:30em}</style>
</head><body><h1>${html(title)}</h1><p>${html(text)}</p></body></html>`;

async function answer(sock, status, body) {
  const bytes = enc.encode(body);
  const w = sock.writer;
  await w.write(enc.encode(`HTTP/1.1 ${status}\r\ncontent-type: text/html; charset=utf-8\r\ncontent-length: ${bytes.length}\r\n`
    + `cache-control: no-store\r\nreferrer-policy: no-referrer\r\nx-content-type-options: nosniff\r\n`
    + `content-security-policy: default-src 'none'; style-src 'unsafe-inline'\r\nconnection: close\r\n\r\n`));
  await w.write(bytes);
  await w.close();
}

/** Listens on `port` (0: any free one). `take(query)` is asked about each
 *  request for `path`, and says whether it was the one waited for.
 *  -> { port, reply(body), close() } */
async function listen(host, port, path, take) {
  const servers = [], socks = new Set();
  const waiting = new Set();   // a reloaded tab asks twice
  const drop = (sock) => { socks.delete(sock); waiting.delete(sock); try { sock.close(); } catch {} };
  const serve = async (sock) => {
    socks.add(sock);
    try {
      const { readable, writable } = await sock.opened;
      sock.writer = writable.getWriter();
      const dec = new TextDecoder();
      let head = '';
      for (const r = readable.getReader(); !head.includes('\r\n\r\n');) {
        const { value, done } = await r.read();
        if (done || head.length > MAX_REQUEST) return;
        head += dec.decode(value, { stream: true });
      }
      const target = /^GET (\/[^\s#]*) HTTP\/1\.[01]\r\n/.exec(head)?.[1];
      const q = target?.indexOf('?') ?? -1;
      if (q < 0 || target.slice(0, q) !== path) return await answer(sock, '404 Not Found', page('Not found', ''));
      if (!take(new URLSearchParams(target.slice(q + 1)))) return await answer(sock, '400 Bad Request', page('This sign-in is over', 'Close this tab and start again in the app.'));
      waiting.add(sock);
    } catch {} finally { if (!waiting.has(sock)) drop(sock); }
  };
  const open = async (ip) => {
    const server = await tjs.listen('tcp', ip, port);
    const { readable, localPort } = await server.opened;
    servers.push(server);
    port = localPort;
    (async () => {
      for (const r = readable.getReader(); ;) {
        const { value, done } = await r.read();
        if (done) return;
        serve(value);
      }
    })().catch(() => {});
  };
  try { await open(host === '[::1]' ? '::1' : '127.0.0.1'); } catch (e) {
    throw fail('port', e?.code === 'EADDRINUSE' ? `port ${port} is in use` : clean(e?.message ?? e));
  }
  // Browsers try ::1 first for "localhost"
  if (host === 'localhost') await open('::1').catch(() => {});
  return {
    port,
    /** To the tab that's waiting. Works after close(). */
    reply: (body) => Promise.all([...waiting].map((s) => answer(s, '200 OK', body).catch(() => {}).finally(() => drop(s)))),
    close() {
      for (const s of servers) try { s.close(); } catch {}
      for (const s of [...socks]) if (!waiting.has(s)) drop(s);
    },
  };
}

/** title: the app's, for the page in the browser. openUrl(url): in the user's
 *  browser. schemes: "urlScheme" as a list. noLinks: why myapp:// links don't
 *  reach this copy of the app, or null. */
export function createOAuth({ title, openUrl, schemes = [], noLinks = null }) {
  let current = null;            // the sign-in the browser is busy with
  const refreshing = new Map();  // two refreshes with one token: the second would find it used up

  async function signIn(opts) {
    const o = options(opts, ['authorizeUrl', 'tokenUrl', 'clientId']);
    const url = serverUrl(o.authorizeUrl, 'authorizeUrl');
    serverUrl(o.tokenUrl, 'tokenUrl');
    let redirect = String(o.redirect ?? 'http://127.0.0.1');
    const loop = LOOPBACK.exec(redirect);
    const scheme = /^([a-z][a-z0-9+.-]*):/i.exec(redirect)?.[1].toLowerCase();
    if (!loop) {
      if (!scheme || scheme === 'http' || scheme === 'https') {
        throw new TypeError('oauth: redirect has to be http://127.0.0.1, http://localhost or http://[::1], with or without a port and path, or a link to the app such as myapp://signed-in');
      }
      if (!schemes.some((s) => String(s).toLowerCase() === scheme)) throw new TypeError(`oauth: ${scheme}: links don't open this app. Add "urlScheme": "${scheme}" to tinyjs.json`);
      if (noLinks) throw new TypeError(`oauth: ${scheme}: links ${noLinks}. Use the redirect http://127.0.0.1 instead`);
    }
    // The user closed the tab and tried again: the new one counts
    const before = current;
    before?.stop(fail('cancelled', 'another sign-in started'));

    const state = random(), verifier = random();
    let settle, stop, closed, server = null;
    const back = new Promise((resolve, reject) => { settle = { resolve, reject }; });
    const stopped = new Promise((_, reject) => { stop = reject; });
    for (const p of [back, stopped]) p.catch(() => {});
    const me = {
      stop,
      closed: new Promise((r) => { closed = r; }),   // its port is free again
      /** What came back in the browser. -> was it ours? */
      take(query) {
        const error = query.get('error');
        // An answer to something else, or made up. Some servers leave the state
        // out of an error, which can do no more than end this.
        if (query.get('state') !== state && !(error && !query.has('state'))) return false;
        if (error) settle.reject(fail(/^[\w.-]{1,64}$/.test(error) ? error : 'server_error', clean(query.get('error_description'))));
        else if (query.get('code')) settle.resolve(query.get('code'));
        else return false;
        return true;
      },
      takesUrl(link) {
        const [from, query = ''] = link.split('#')[0].split(/\?(.*)/s);
        const same = (a) => a.toLowerCase().replace(/\/+$/, '');
        return !loop && same(from) === same(redirect) && me.take(new URLSearchParams(query));
      },
    };
    current = me;
    const timer = setTimeout(() => settle.reject(fail('timeout', "the sign-in wasn't finished in the browser")), Math.min(Number(o.timeout) || 600000, 2 ** 31 - 1));
    const say = (ok) => server?.reply(page(title, ok ? o.page?.done ?? `You're signed in. You can close this tab and go back to ${title}.`
      : o.page?.failed ?? `Sign-in didn't finish. Close this tab, go back to ${title} and try again.`));
    try {
      await before?.closed;
      if (loop) {
        server = await listen(loop[1].toLowerCase(), Number(loop[2] ?? 0), loop[3] ?? '/', me.take);
        redirect = `http://${loop[1]}:${server.port}${loop[3] ?? ''}`;
      }
      for (const [k, v] of Object.entries(o.params ?? {})) url.searchParams.set(k, String(v));
      const scope = Array.isArray(o.scopes) ? o.scopes.join(' ') : o.scopes;
      if (scope) url.searchParams.set('scope', String(scope));
      for (const [k, v] of Object.entries({
        response_type: 'code', client_id: o.clientId, redirect_uri: redirect, state,
        code_challenge: base64url(new Uint8Array(await crypto.subtle.digest('SHA-256', enc.encode(verifier)))),
        code_challenge_method: 'S256',
      })) url.searchParams.set(k, String(v));
      if (current === me) await openUrl(url.href);
      const code = await Promise.race([back, stopped]);
      const tokens = await Promise.race([stopped,
        askServer(o, { grant_type: 'authorization_code', code, redirect_uri: redirect, code_verifier: verifier })]);
      await say(true);
      return tokens;
    } catch (e) {
      await say(false);
      throw e;
    } finally {
      clearTimeout(timer);
      server?.close(); closed();
      if (current === me) current = null;
    }
  }

  return {
    signIn,
    /** New tokens for a refresh token. Many servers send a new refresh token
     *  too, and the old one stops working; if not, it's the one you gave. */
    async refresh(opts, refreshToken) {
      const o = options(opts, ['tokenUrl', 'clientId']);
      if (typeof refreshToken !== 'string' || !refreshToken) throw new TypeError('oauth: refreshToken is missing');
      const key = JSON.stringify([o.tokenUrl, o.clientId, refreshToken]);
      if (!refreshing.has(key)) {
        refreshing.set(key, askServer(o, { grant_type: 'refresh_token', refresh_token: refreshToken })
          .then((t) => ({ ...t, refreshToken: t.refreshToken ?? refreshToken }))
          .finally(() => refreshing.delete(key)));
      }
      return refreshing.get(key);
    },
    /** Stop waiting for the browser. -> was there a sign-in to stop? */
    async cancel() {
      const was = current;
      current = null;
      was?.stop(fail('cancelled'));
      return !!was;
    },
    /** A link that opened the app. -> was it the end of a sign-in? */
    takesUrl: (link) => current?.takesUrl(String(link)) ?? false,
  };
}
