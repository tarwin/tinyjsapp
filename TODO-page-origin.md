# pageOrigin — serve the app's pages from app://localhost/ (#123)

Planned 2026-11-30. Status: implemented on `feat/123-page-origin`; macOS
verified (dev + packaged), Windows verified (dev + packaged, x64 launcher;
two launcher fixes, see TODO-verify.md), Linux verified (dev + built,
arm64; `<video>`/`<audio>` needed a loopback media server, "Linux media"
below). Per-OS ticks in TODO-verify.md.

## Why

The built frontend loads from `file:///…/dist/index.html`, an opaque
`null` origin. That breaks things a web build takes for granted:

- History-mode routers (`createWebHistory()`, React Router's
  `BrowserRouter`) see the path `/Users/…/dist/index.html`, match no
  route, and a reload on `/settings` is a missing file. Apps work around
  it by switching to hash history when `'tiny' in window` (#123), which
  is ugly and differs from the web build.
- `location.href` is long and exposes the install path.
- No response headers: no COOP/COEP, so no `crossOriginIsolated`
  (`SharedArrayBuffer`, wasm threads).
- The opaque-origin workarounds we already carry (the `crossorigin`
  module-script fix, `file://` access flags, #99) exist only because of
  `file://`.

Option 2 from the thread (a JS `protocol.handle`-style handler per
request) is NOT part of this. Each request would cross the socket to the
backend process. Park it until someone needs generated responses.

## Config

```json
{ "pageOrigin": "app" }
```

- `"file"` (default): today's behaviour, unchanged.
- `"app"`: the main frame and `win.open` pages load from
  `app://localhost/<path relative to the frontend dist dir>`.
- An enum, not a boolean, so later values (a custom scheme name,
  `https://app.localhost` for Windows) don't change the key's type.
- Top-level, next to `url` and `readAccess`. Ignored when the frontend
  comes from a dev server (`devUrl`), which already has a real origin.
  `tinyjs dev` WITHOUT a dev server uses it, so dev matches the build.
- Add to docs/public/schema/tinyjs.schema.json; run
  `python3 test/config-schema/coverage.py`.

Decided against:
- Arbitrary scheme strings (the #123 proposal). They collide with
  `urlScheme` (deep links: does `myapp://x` navigate in-app or go to the
  OS?) and need a reserved-name deny-list. Can be added later as another
  enum value without breaking anyone.
- Host = app id. The origin keys `localStorage`/IndexedDB, so renaming
  the id would silently wipe them. Host is always `localhost`.

## Serving rules (same on all three launchers)

- Root = the frontend dist dir (the dir `index.html` is loaded from
  today). Resolve the path, `realpath` it, refuse anything outside the
  root (`..`, symlinks out). Regular files only.
- Path ends in `/` → `index.html` in that dir.
- **SPA fallback**: no file found AND the last path segment has no `.`
  → serve the root `index.html` with 200. A missing path WITH an
  extension → 404 (so a missing `app.js` errors instead of parsing HTML).
- `Content-Type` by extension, with pinned types where engines are
  picky: `.wasm` `application/wasm` (streaming compile), `.mjs`/`.js`
  `text/javascript`, `.json`, `.svg`, media types as in
  `tiny_media_file_mime` (launcher-macos.cc).
- Byte ranges (`Range` → 206 + `Content-Range`), or `<video>` can't seek.
- Headers: `Cache-Control: no-cache`. COOP/COEP opt-in is a likely
  follow-up (`"pageHeaders"`?). Not in v1, but don't design it out.
- Respond from native code. No backend round trip.

## Per platform

### macOS (WKWebView)
- `WKURLSchemeHandler` for `app`, registered on every configuration the
  way `tiny-media` is (the `-[WKWebView init…]` swizzle). Main's config is
  built inside the webview lib (see #99), so check the swizzle really
  covers main before the first load.
- Load `app://localhost/index.html` instead of `loadFileURL:`.
- MEASURE whether a custom-scheme page is a secure context
  (`isSecureContext`, `navigator.gpu`). If not, find the switch; WebGPU
  depends on it (see load_html_file's comment on why we use file://).

### Linux (WebKitGTK)
- `webkit_web_context_register_uri_scheme("app", …)` next to tiny-media's.
- `webkit_security_manager_register_uri_scheme_as_secure` and
  `…_as_cors_enabled` for `app`.
- Range requests: build the response with `webkit_uri_scheme_response_new`
  so status and headers can be set (needs WebKitGTK ≥ 2.36; check the
  22.04 floor).

#### Linux media (loopback server) — security code
WebKitGTK's GStreamer player loads only http(s) and blob: URLs through
WebKit's loader; for any other scheme it fails with
MEDIA_ERR_SRC_NOT_SUPPORTED (`MediaPlayerPrivateGStreamer … FormatError`)
before a request is made. Measured on 2.52.6, 2026-11-30: `<video>`,
`<audio>` and `tiny.fileURL` media on an app:// page never reached the
scheme handler, while a blob: of the same file played and seeked. So no
scheme-handler or GStreamer-plugin fix exists; the launcher serves media
over loopback instead (`media_srv_*` in launcher-linux.cc, `pageOrigin:
"app"` only, Linux only, automatic):
- libsoup `SoupServer` on 127.0.0.1:<random port>; every path starts with a
  per-run 128-bit secret from getrandom (`/<secret>/v.webm`,
  `/<secret>/__tiny/file/<abs>`). Same lookup as app:// (`app_lookup`)
  minus the SPA fallback.
- Who learns the secret: a document-start user script, top frame only,
  allow-listed to `app://localhost/*`, which also checks `location.origin`
  itself before defining `window.__TINY_MEDIA_BASE` (non-writable). Remote
  windows and remote iframes inside the app page never get it (measured,
  test/page-origin).
- The server refuses (403, logged): the wrong secret (compared without an
  early exit), a Host other than its own `127.0.0.1:<port>` (DNS
  rebinding), an Origin other than `app://localhost`, `Accept: text/html`,
  and any type a media element wouldn't play (only audio/*, video/*,
  application/ogg, application/octet-stream). GET/HEAD only. Responses carry
  ACAO `app://localhost`, `Vary: Origin`, nosniff and `CSP: sandbox`.
  Bodies stream from the file 256 KiB at a time (pread on `wrote-chunk`):
  no whole-file copy, no mmap a truncated file could SIGBUS.
- tiny.js points media at it: `src` setters on HTMLMediaElement and
  HTMLSourceElement, `setAttribute('src')`, `new Audio(url)`, and a
  MutationObserver for markup (parser, innerHTML). Only URLs that resolve to
  `app://localhost` change; blob:, http(s) and data: are left alone. `src`
  reads back the app:// URL; `currentSrc` is the loopback one. A media
  element without `crossorigin` gets `anonymous`, so Web Audio
  (MediaElementSource) taps it untainted.
- What the secret grants is no more than the app page already has: it can
  `fetch(tiny.fileURL(any file))` on app:// anyway.
- Not covered: media inside an app:// iframe (tiny.js is top-frame only),
  markup inside shadow roots set without the property/setAttribute paths,
  and an app CSP whose `media-src` doesn't allow
  `http://127.0.0.1:*` (docs say so).

### Windows (WebView2)
- No custom scheme exists on Windows today (tiny-media is mac/linux only).
- `ICoreWebView2CustomSchemeRegistration` for `app`:
  `TreatAsSecure = TRUE`, `HasAuthorityComponent = TRUE`. Set on the
  environment OPTIONS, before the environment is created, so it is one
  registration for every window.
- Serve via `WebResourceRequested` with filter `app://*`.
- Known limit: no service workers on custom schemes. Document it.
- Alternative kept in reserve: `SetVirtualHostNameToFolderMapping` →
  `https://app.localhost/` (what Tauri does on Windows). Service workers
  work, but `location.origin` would differ from macOS/Linux, and the
  folder mapping has no SPA fallback. Not v1.

## Trust paths — security code

Every place that treats `file://` as "the app's own page" must also
treat EXACTLY `app://localhost` as its own. Nothing wider: not other
hosts, and not other schemes.

- Launchers' origin stamp on CALL (the LAST array element, see
  CLAUDE.md): must produce `app://localhost` for these pages
  (launcher-macos.cc ~3175, launcher-linux.cc ~6280, launcher-win.cc
  ~6977).
- `origin == "file://"` trust checks: launcher-macos.cc 3203,
  launcher-linux.cc 950, and Windows' equivalent (media permission
  auto-allow, nav/popup/download policy).
- bridge.js: `ownPageOrigins` (createApp), `shellOpenAllowed`,
  `eventScript` (it tests `location.origin === …` for non-file origins;
  check the engines report `app://localhost` there), line 2247.
- GOTCHA: WHATWG `new URL('app://localhost/').origin` is `"null"`
  (a non-special scheme has an opaque origin in the URL spec). Never
  derive the app origin with `new URL(...).origin` in bridge.js or
  tiny.js. Hard-code `'app://localhost'`. The engines themselves give a
  registered scheme a tuple origin, but VERIFY `location.origin` on all three.
- Containment: a remote page (site wrapper, `embedHosts` iframe, a popup)
  must not be able to READ `app://localhost/…`, and attacker content must
  never run under that origin. See "As built" below for how, and for what
  a remote page can still do. Probe it as a hostile page would
  (test/page-origin does), not only through our own client.
- The `crossorigin` module-script workaround (macOS ~9328, Linux ~1016)
  is for file:// documents. Check it doesn't misfire, and that Vite's
  `crossorigin` scripts load without it on app://.

## As built (2026-11-30): decisions and what's left

- **Requests are gated in the handler, not by blocking navigation.** A
  request with an `Origin` header must carry `app://localhost`; one without
  is judged by the window's top document (macOS `mainDocumentURL`, Linux
  the webview URI, Windows the sender's `Source`), which must be
  `app://localhost`. So a remote window, or the app after navigating to a
  remote site, gets nothing; a remote cors `fetch` gets nothing. Windows
  adds a browser-side lock: the scheme registration's AllowedOrigins is
  just `app://localhost`.
- **Navigating to app:// is NOT blocked.** A remote page that sends a frame
  or the window to `app://localhost/` only gets the app's own files, its
  own code, running under its own origin, which is the same as the app
  loading them. The danger would be attacker content under this origin.
  The served root is the bundle's frontend; the one route that reaches
  other files, `/__tiny/file/`, refuses `Accept: text/html` and sends
  `CSP: sandbox`, so a downloaded .html there never runs as the app.
- **Known and accepted:** a remote iframe INSIDE an app page can load
  app:// files as no-cors subresources (`<script>`, `<img>`), because
  without an Origin header the top document is the only signal and it's
  ours (the same frame-blind model as CALL stamping on Linux). It can't
  read them. Measured on macOS: the iframe's `<script src=app://…/mod.js>`
  loaded, its cors fetch failed.
- **fileURL roots follow each OS's file:// rules:** macOS serves the page's
  own read root (its folder, or the parent when `shared/` sits beside it)
  plus `readAccess`, on any volume; Linux and Windows serve any local file,
  as their `file://` pages could already load.
- `../shared/x.js` from the root page resolves to `/shared/x.js`; a
  missing `/shared/…` falls back to the root's sibling `shared/`.
- The root's `index.html` loads as `app://localhost/` (not
  `/index.html`), so a router starts on its `/` route.
- Responses are text with charset=utf-8 for html/js/css/json, which
  `file://` never declared.
- Linux media rides a loopback server ("Linux media" above): WebKitGTK's
  media stack can't load a custom scheme at all.
- Left for later: COOP/COEP headers, a custom scheme name, Windows
  service workers (unsupported on custom schemes).

## Knock-on API work

- `tiny.fileURL(path)`: an `app://` page can't load `file://`
  subresources. Under `pageOrigin: "app"` it must return a served URL,
  `app://localhost/__tiny/file/<path>` (done; roots per OS in "As
  built").
- #99 stays open: it still matters to `"file"` apps.

## Docs

- New section on the config page: what it changes, the SPA fallback rule,
  Vite `base: '/'` (not `'./'`) for history routers.
- Say plainly: **switching an existing app to `"app"` starts with empty
  `localStorage`/IndexedDB/cookies**, because the origin changes. No
  migration helper in v1.
- tinyjs.json schema, CHANGELOG, api-map if tiny.d.ts changes.

## Verify (copy into TODO-verify.md per OS when built)

- [ ] Vite + vue-router `createWebHistory()` app: navigate, reload on a
      deep route, back/forward. Packaged build, not dev.
- [ ] `location.origin === 'app://localhost'`, `isSecureContext`, WebGPU
      present (macOS), clipboard write.
- [ ] Missing `/foo.js` → 404, missing `/foo` → index.html.
- [ ] `<video>` from app:// seeks (Range).
- [ ] `.wasm` with `WebAssembly.instantiateStreaming`.
- [ ] `../` and symlink escapes refused.
- [ ] `fileURL` outside the dist dir, with and without `readAccess`.
- [ ] Gate: CALL from an app:// page gets full access, CALL from a
      wrapped remote page doesn't. Remote page cannot frame/fetch/navigate
      to app://localhost.
- [ ] `"file"` (default) apps: no behaviour change.
