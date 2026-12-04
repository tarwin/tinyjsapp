# File handles: fast page ↔ disk I/O (#128)

Branch `feat/file-handles`. Started as a spike on 2026-12-03 (macOS only).

## Why

A page can read local files fast (`tiny.fileURL` + `fetch`, served by the
launcher), but it can only WRITE through the backend RPC, base64 in a JSON
line. That's ~5× slower for 8 KB pages and unusable for big files (10 MB
took 28 s in the spike). #128 wants PGlite (Postgres in WASM). Running it in
the webview is the right call (JIT WASM, extensions like pgvector work, no
txiki WAMR byte-patching), as long as its data folder can live on disk.

Decision: tinyjs ships a generic file-handle API. The PGlite adapter
(`TinyFS`, ~1.4 KB gz) is NOT part of tinyjs. It lives in an example app
(tinyjsapp-examples), maybe published separately later.

## What the spike proved (macOS, WKWebView)

- `fetch()` request bodies reach the app:// scheme handler (`HTTPBody`):
  ArrayBuffer, Uint8Array and string arrive whole. **A Blob arrives EMPTY**,
  so `tiny` must turn Blobs into bytes before sending.
- Synchronous XHR from a dedicated Worker to app:// works. That's the
  blocking I/O Emscripten's filesystem needs.
- COOP/COEP on app:// pages makes `crossOriginIsolated` true, but
  `SharedArrayBuffer` is STILL undefined in WKWebView. So no Atomics.wait
  fallback on macOS. Sync XHR is the route.
- A loopback HTTP server in the backend (`tjs.serve`) is fine for bulk
  (~600 MB/s) but ~7 ms a request, so it's no good for page-sized I/O.
- PGlite 0.3.16, unmodified, in a Worker on a ~150-line custom filesystem
  (`test/file-handles/app/src/frontend/tinyfs.js`) wrote a normal Postgres
  data folder; every committed row survived `kill -9` and reopen.

### macOS numbers (M-series, 2026-12-03)

300 random 8 KB pages, one at a time:

| Path | writes/s | reads/s |
|---|---|---|
| app:// launcher, async fetch | 3,400–3,600 | 5,700–6,700 |
| app:// launcher, Worker sync XHR | 3,300–4,000 | 5,200–5,500 |
| base64 RPC (today) | ~670 | ~2,300–2,500 |
| backend loopback | ~140 | ~280 |

Bulk (write + read, verified): app:// 50 MB in 25–37 ms / 20–31 ms;
loopback 73–106 / 55–64 ms; RPC 10 MB write 28 s (mostly a JS base64
decoder in QuickJS), read 0.8 s.

PGlite (10,000 rows + 200 single-row commits):

| | memory | disk, fsync WAL | disk, no fsync |
|---|---|---|---|
| open empty folder (initdb) | 0.47 s | 2.9 s (10.7k requests, 44 MB) | 2.1 s |
| create + 10k-row insert | 20 ms | 75 ms | 72 ms |
| single-row commit | 0.13 ms | 5.2 ms (F_FULLFSYNC ≈ 4.8) | 0.34 ms |
| indexed lookup | 0.10 ms | 0.14 ms (0 requests) | 0.10 ms |
| reopen after kill -9 | – | 0.54 s, 10,200/10,200 rows | – |

One 50 MB app:// read failed once ("Load failed") with COI headers on; not
seen again in two more runs. Watch for it.

## Spike endpoints (THROWAWAY: no tokens, fixed root only)

All under the app:// handler, on pages served with `"pageOrigin": "app"`,
marked `SPIKE(file-handles)` in launcher-macos.cc. Port these exactly so
the same test app runs on every OS. Root = `$TINYJS_SPIKE_DIR`; refuse
(403) if unset. Path segments must match `[A-Za-z0-9._-]+` and not be
`.`/`..`. Do disk work off the UI thread.

- `/__tiny/spike/echo` (any method): `{"method","how","len","ctype"}` —
  what body the webview handed over (`how` = where it came from).
- `/__tiny/spike/f/<name>` (flat file in the root):
  `GET` honours `Range` (reuse the existing range/stream code);
  `PUT` writes the body at header `X-At` (default 0) → `{"how","written","size"}`;
  `POST ?op=size|fsync|truncate&n=` → `{"op","rc","size"}`.
- `/__tiny/spike/fs/<rel path>` (a tree, for PGlite). Always 200;
  failure is `{"err":"ENOENT"}` (ENOENT EEXIST ENOTDIR EISDIR ENOTEMPTY EBADF,
  else `E<n>`):
  `GET ?at=&len=` → raw bytes, short at EOF;
  `PUT ?at=` → body written there (create if missing) → `{"n"}`;
  `POST ?op=stat` → `{"dir","size","mode","mtime"}` (mode = POSIX st_mode
  bits; on Windows synthesize 0o040755 / 0o100644);
  `readdir` → `{"names":[…]}` (no `.`/`..`); `mkdir`, `rmdir`, `unlink`,
  `create` (O_CREAT, no truncate), `truncate&n=`, `rename&to=<rel path>`
  (Windows: replace an existing target, as POSIX rename does — MoveFileEx
  MOVEFILE_REPLACE_EXISTING), `fsync` (Windows FlushFileBuffers; Linux fsync).
- `TINYJS_SPIKE_COI=1`: add `Cross-Origin-Opener-Policy: same-origin` and
  `Cross-Origin-Embedder-Policy: require-corp` to app:// page responses.

### Per-OS notes

- **Windows (WebView2)**: body = `args->get_Request()->get_Content()`
  (an IStream; null for no body). Check a Blob body there too. Sync XHR from
  a Worker to the custom scheme is the big unknown. SharedArrayBuffer under
  COOP/COEP is likely to work in Chromium, which would make Atomics.wait
  an option.
- **Linux (WebKitGTK)**: body = `webkit_uri_scheme_request_get_http_body()`
  (WebKitGTK 2.40+, a GInputStream). Check the version on the 22.04 floor
  before relying on it. If it's missing there, the existing app:// loopback
  media server could carry `/__tiny/spike/*` instead. Expect the macOS Blob
  quirk here too (same engine).

## Running the test app

```sh
node test/file-handles/fetch-pglite.mjs          # once: PGlite into vendor/ (gitignored)
cd test/file-handles/app
TINYJS_SPIKE_DIR=/some/empty/dir tinyjs dev       # bench + probes
TINYJS_SPIKE_PHASE=pg1 TINYJS_SPIKE_DIR=… tinyjs dev   # PGlite create + write
#   … wait for "file-handles: KILLME", then kill -9 the launcher
TINYJS_SPIKE_PHASE=pg2 TINYJS_SPIKE_DIR=… tinyjs dev   # reopen + verify
```

Extra knobs: `TINYJS_SPIKE_DURABLE=none|wal|all` (fsync policy),
`TINYJS_SPIKE_COI=1`. Results print as `file-handles: PASS|FAIL|INFO|STEP …`
in the dev console as they happen; each step has a deadline, so a hang
names itself. Use a NEW empty dir per pg1 run. Windows PowerShell:
`$env:TINYJS_SPIKE_DIR='C:\…'; tinyjs dev`. Kill: macOS
`pgrep -x launcher-macos`, Linux `pgrep -x launcher-linux` (see CLAUDE.md
for the rules), Windows `taskkill /F /IM launcher-win.exe`.

## Checklist

- [x] macOS: request bodies, Worker sync XHR, bench, PGlite pg1/pg2 (2026-12-03)
- [ ] Windows: port spike endpoints to launcher-win.cc, run bench + pg1/pg2
- [ ] Linux: port spike endpoints to launcher-linux.cc (check WebKitGTK body API
      on 22.04), run bench + pg1/pg2
- [ ] Decide the API from all three results (below), then replace the spike
      endpoints with it. Spike code must not reach main.
- [ ] Example app in tinyjsapp-examples using TinyFS on the real API.

## API sketch (not final)

```js
// Access is granted by the backend: a dialog-picked path, the app data
// folder, or app.files.grant(win, path, mode). The page gets a token, never a path.
const dir = await tiny.files.open(dataPath + '/mydb', { dir: true, write: true });
const f = await dir.file('notes.bin', { create: true });
await f.write(bytes, { at: 0 }); await f.read(8192, { at: 4096 });
await f.getSize(); await f.truncate(n); await f.flush(); await f.close();
const h = f.syncHandle();   // Worker only; FileSystemSyncAccessHandle shape
h.read(buf, { at }); h.write(buf, { at }); h.getSize(); h.flush();
// plus dir.stat / readdir / mkdir / rmdir / unlink / rename, sync and async
```

### Security (same weight as the site-wrapper `api` gate)

- Tokens: random, per window, revoked on navigation and window close,
  checked by the launcher on every request. The page can't name a path;
  paths resolve under the granted root (realpath, no `..`, no symlink
  escape, including a symlink swapped in AFTER the grant).
- Never for remote/site-wrapper origins unless the `api` gate allows it.
- Verify like a hostile page (guessed token, another window's token, token
  after navigation, iframe on another origin), not only through our client.
- Responses are never documents (no text/html; `Content-Security-Policy: sandbox`).
