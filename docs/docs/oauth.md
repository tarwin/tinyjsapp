---
title: "sign-in (OAuth)"
---

# sign-in (OAuth)

<p class="tagline">app.oauth — sign in with Google, GitHub, Microsoft or any other OAuth 2.0 service</p>

`app.oauth.signIn` opens the service's sign-in page in the user's own browser, waits for them to come back, and gives you the tokens. It works with any service that has OAuth 2.0 with an authorization code, which is nearly all of them.

It uses the browser because services like Google refuse to show their sign-in page inside an app's window. The user is often signed in there already, and can see from the address bar whose page it is.

```js
// src/backend/main.js
const google = {
  authorizeUrl: 'https://accounts.google.com/o/oauth2/v2/auth',
  tokenUrl: 'https://oauth2.googleapis.com/token',
  clientId: '1234.apps.googleusercontent.com',
  scopes: ['openid', 'email'],
};

export const api = {
  async signIn(_params, app) {
    const tokens = await app.oauth.signIn(google);
    await app.secrets.set('google', tokens.refreshToken);
    app.show();                      // the browser is still in front
    return true;
  },
};
```

You get the client id by registering your app with the service. See [the services](#services) for where, and what to fill in.

A page can do the same with `tiny.app.oauth`. The tokens are then in the page, so the backend is the better place for them.

## the options {#options}

| option | |
|---|---|
| `authorizeUrl`, `tokenUrl` | the service's two addresses, called authorization and token endpoint in its docs. They have to be `https`, or `http` on this computer |
| `clientId` | which app is asking |
| `scopes` | what you want to do, such as `['email']`. A list is joined with spaces. For a service that wants commas, give one string |
| `redirect` | where the browser [comes back to](#redirect), `'http://127.0.0.1'` by default |
| `clientSecret` | only if the service [insists](#client-secret) |
| `params` | extra parameters for the sign-in page, such as `{ prompt: 'consent' }` |
| `tokenParams` | extra fields for the token request |
| `basicAuth` | `true` sends the client id and secret in an `Authorization` header, for services that ask for HTTP Basic |
| `timeout` | how long to wait for the user, in ms. 10 minutes by default |
| `page` | `{ done, failed }`: what the browser tab says at the end, in your own words or language |

You get:

| | |
|---|---|
| `accessToken` | goes in the `Authorization` header of your requests |
| `refreshToken` | gets [new tokens](#refresh) later. `null` if the service gives none |
| `expiresAt` | when the access token stops working, in ms like `Date.now()`. `null` if the service doesn't say |
| `idToken` | [who signed in](#who), if you asked for the `openid` scope |
| `scope` | what the user agreed to, if the service says. It can be less than you asked for |
| `tokenType` | `'Bearer'`, nearly always |
| `raw` | the service's whole answer |

## staying signed in {#refresh}

An access token often lasts an hour. The refresh token gets you a new one without the user. tinyjs doesn't store either, so keep the refresh token in [secrets](./secrets):

```js
let tokens = null;

// An access token that works, or null: ask the user to sign in
async function accessToken(app) {
  if (tokens && (tokens.expiresAt ?? Infinity) > Date.now() + 60_000) return tokens.accessToken;
  const saved = await app.secrets.get('google');
  if (!saved) return null;
  try {
    tokens = await app.oauth.refresh(google, saved);
  } catch (e) {
    if (e.code !== 'invalid_grant') throw e;   // no connection: try again later
    await app.secrets.delete('google');
    return null;
  }
  await app.secrets.set('google', tokens.refreshToken);
  return tokens.accessToken;
}

async function profile(app) {
  const token = await accessToken(app);
  if (!token) return null;
  const res = await fetch('https://openidconnect.googleapis.com/v1/userinfo', {
    headers: { authorization: 'Bearer ' + token },
    redirect: 'error',               // a redirect would take the token along
  });
  return res.json();
}
```

**Save `refreshToken` after every refresh.** Many services send a new one each time and stop accepting the old one. If the service doesn't, you get the old one back.

Store the refresh token, not the access token. Windows holds 2560 bytes per secret, and some access tokens are longer than that.

To sign out, delete the secret and forget `tokens`. If the service has an address for revoking tokens, call it too.

## who signed in {#who}

With the `openid` scope, `idToken` says who the user is. The middle part is JSON:

```js
const part = tokens.idToken.split('.')[1];
const who = JSON.parse(new TextDecoder().decode(Uint8Array.fromBase64(part, { alphabet: 'base64url' })));
who.sub;     // the user's id with this service: it stays the same
who.email;   // with the email scope: it can change
```

That's fine for showing a name in your app, because the token came straight from the service. **Your own server mustn't trust it like that.** Anyone can send a server a token they made up, so check its signature there.

## the way back {#redirect}

The service sends the browser back to an address you registered with it. Yours has to match what you registered.

| `redirect` | |
|---|---|
| `'http://127.0.0.1'` | this computer. The app listens on a free port until the sign-in is over, and only this computer can reach it |
| `'http://localhost/callback'` | the same, for services that want `localhost` or a path |
| `'http://127.0.0.1:8123/callback'` | the same on a fixed port, for services that check it. If another program has that port, `signIn` fails with `port` |
| `'myapp://signed-in'` | a link that opens the app |

Use `127.0.0.1` where you can. It works in `tinyjs dev`, in portable apps and on all three systems.

For a link, add the scheme to [`urlScheme`](./config#urlScheme). Links [only open a built app](./deep-links), so it doesn't work in `tinyjs dev`, nor in a [portable](./portable-apps) copy on Windows or Linux. `signIn` says so instead of waiting. Some services only take a scheme with a dot in it, such as `com.example.notes:/signed-in`. The link goes to `signIn` and doesn't reach `onOpenUrl`. Browsers ask before they open an app.

## client secrets {#client-secret}

A desktop app can't keep a secret, since anyone can open its files and read it. `signIn` protects each sign-in in another way, called PKCE, so most services don't ask desktop apps for one.

Some do. Then it's no longer a secret, and somebody could use it to pose as your app. It doesn't open your users' accounts by itself. If that's a problem, set `tokenUrl` to a server of your own that adds the secret and passes the request on.

Never use a client that has other rights, such as one your website's server uses. Register a separate one for the desktop app.

## the services {#services}

The settings below come from each service's docs in December 2026.

::: tabs
== Google

In the [Google Cloud console](https://console.cloud.google.com/apis/credentials), create an OAuth client ID with the application type **Desktop app**. There's no address to register.

```js
const google = {
  authorizeUrl: 'https://accounts.google.com/o/oauth2/v2/auth',
  tokenUrl: 'https://oauth2.googleapis.com/token',
  clientId: '1234.apps.googleusercontent.com',
  scopes: ['openid', 'email', 'https://www.googleapis.com/auth/calendar.readonly'],
};
```

A desktop client gets a secret too. Google's docs call it optional and say that desktop apps can't keep it confidential. If Google answers that it's missing, pass it as `clientSecret`.

== GitHub

In **Settings > Developer settings > OAuth Apps**, register an app with the callback URL `http://127.0.0.1/callback`. GitHub ignores the port.

```js
const github = {
  authorizeUrl: 'https://github.com/login/oauth/authorize',
  tokenUrl: 'https://github.com/login/oauth/access_token',
  clientId: 'Ov23li…',
  clientSecret: '…',                       // GitHub insists
  redirect: 'http://127.0.0.1/callback',
  scopes: ['read:user', 'offline_access'],
};
```

With `offline_access` the token lasts eight hours and comes with a refresh token. Without it, the token doesn't expire and `refreshToken` is `null`. Apps registered from January 5, 2027 only get tokens that expire.

When a refresh token no longer works, GitHub answers `bad_refresh_token` instead of `invalid_grant`.

== Microsoft

In the [Entra admin center](https://entra.microsoft.com), register an app, add the platform **Mobile and desktop applications**, and give it the address `http://localhost`. Microsoft ignores the port.

```js
const microsoft = {
  authorizeUrl: 'https://login.microsoftonline.com/common/oauth2/v2.0/authorize',
  tokenUrl: 'https://login.microsoftonline.com/common/oauth2/v2.0/token',
  clientId: '00000000-0000-0000-0000-000000000000',
  redirect: 'http://localhost',
  scopes: ['openid', 'email', 'offline_access', 'User.Read'],
};
```

There's no refresh token without `offline_access`. Don't add a client secret: Microsoft doesn't allow one here. In place of `common`, you can write `organizations`, `consumers` or a tenant's id.

== Spotify

In the [developer dashboard](https://developer.spotify.com/dashboard), create an app with the redirect URI `http://127.0.0.1:8000/callback`. The dashboard wants a port, but accepts any other one when the app signs in. `localhost` isn't allowed.

```js
const spotify = {
  authorizeUrl: 'https://accounts.spotify.com/authorize',
  tokenUrl: 'https://accounts.spotify.com/api/token',
  clientId: '…',
  redirect: 'http://127.0.0.1/callback',
  scopes: ['user-read-currently-playing'],
};
```

No client secret. A refresh token lasts six months, then the user signs in again.

== Another one

Look for "native", "desktop" or "PKCE" in the service's docs, and for these:

1. The authorization and token endpoints. If the service has OpenID Connect, both are in `https://<service>/.well-known/openid-configuration`.
2. Which addresses it takes. Try `http://127.0.0.1` first. If it checks the port, use a fixed one.
3. Whether it wants a client secret from desktop apps, and where: in the body, which is the default, or as HTTP Basic, with `basicAuth: true`.
4. What it needs for a refresh token: often the scope `offline_access`, sometimes a parameter, which goes in `params`.

:::

## when it fails {#errors}

`signIn` and `refresh` reject with an error whose `code` says what happened. A page gets a string that starts with the code: `'access_denied: The user said no'`.

| code | |
|---|---|
| `access_denied` | the user said no |
| `cancelled` | you called `oauth.cancel()`, or started another sign-in |
| `timeout` | nobody finished in the browser. **Closing the tab looks like this**, as the app can't see it |
| `network` | no connection to `tokenUrl` |
| `port` | the fixed port in `redirect` is in use |
| `invalid_grant` | from the service: the refresh token no longer works, so sign in again |
| `http_500` and the like | an answer that isn't an OAuth one |

Anything else comes from the service, with its own explanation in the message. A mistake in the options is a `TypeError`.

Because a closed tab looks like waiting, let the user start again. A new `signIn` ends the one before it with `cancelled`, so the same button can do both. For a "Cancel" button, call `oauth.cancel()`.

If the service shows an error page of its own, such as "redirect_uri mismatch", the browser never comes back. Compare `redirect` with what you registered, letter by letter.

## under an api gate {#gate}

The calls are `oauth.signIn`, `oauth.refresh` and `oauth.cancel` to the [`api`](./config#api) gate in tinyjs.json. The `"wrapper"` preset leaves them off, so a site you [wrap](./site-wrappers) can't use them unless you enable `oauth.*` for it.
