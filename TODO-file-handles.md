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

### Held handles on macOS (2026-12-04)

The spike now holds one fd per path (`spike_open`/`spike_forget`, as on
Linux), for `fs/` reads, writes, create and fsync and `f/` PUT/POST. `f/`
GET still goes through the shared Range `stream:` code, which opens per
request. `TINYJS_SPIKE_NOCACHE=1` opens and closes per request, as before.
Alternating runs, same machine:

| 300 × 8 KB pages | open/close per request | held |
|---|---|---|
| app:// async, writes/s | 3,400–3,900 | 5,100–5,300 |
| app:// Worker sync XHR, writes/s | 3,100–3,750 | 5,000 |
| reads/s (both; `f/` GET not cached) | 5,450–5,650 | 4,900–5,250 |

Bulk 50 MB is the same (~20–25 ms each way). PGlite is the same: initdb
2.26 s held vs 2.06 s not (both 10,754 requests), commit 5.75 vs 5.39 ms
(F_FULLFSYNC dominates), reopen after kill -9 0.53 vs 0.52 s, 10,200/10,200
rows both. So on APFS open/close costs ~0.1 ms per write and nothing that
matters to PGlite; WebKit's per-request IPC (~0.2 ms) is the floor, as on
Linux. Holding handles is still right for the API (Windows needs it).

One 50 MB app:// read failed once ("Load failed") with COI headers on; not
seen again in two more runs. Watch for it.

## What the Windows port showed (WebView2, 2026-12-04)

Spike endpoints ported to launcher-win.cc (`SPIKE(file-handles)`, in
`UncHandler::serve_spike` + the `spike_*` helpers above it). The same test
app runs unchanged; every probe and check passes.

- Request bodies arrive whole through `get_Content()` for ArrayBuffer,
  Uint8Array, string, **and Blob** (unlike WebKit). Read on the UI thread,
  since the IStream belongs to WebView2.
- Worker sync XHR to app:// works. Dedicated-worker requests do raise
  WebResourceRequested, and the origin check passes for them.
- Under `TINYJS_SPIKE_COI=1`, `crossOriginIsolated` is true and
  **SharedArrayBuffer + Atomics.wait exist**, in the page and the Worker.
- **Open + write + close per request is the trap**: ~6 ms each here
  (Defender scans a modified file when its handle closes): 163 writes/s,
  against 100k/s on one held handle. Reads open cheaply. The spike now keeps
  a handle per path open (closed before unlink/rename/rmdir; opt out with
  `TINYJS_SPIKE_NOCACHE=1`). Without that, app:// page writes were 243/s, no
  better than the RPC. The real API must hold handles (it will: tokens map
  to open files), and should do the same on every OS.
- After that, the cost is WebView2's own per-request IPC, ~1.2–1.7 ms a
  round trip. Doing the disk work inline on the UI thread
  (`TINYJS_SPIKE_INLINE=1`) is no faster than the thread pool + deferral, so
  the thread hop isn't the cost.
- Bulk app:// is slow: ~30–50 MB/s writes, ~65–70 MB/s reads. The backend
  loopback beats it 2–5× on bulk (it loses on small requests, as on macOS).
  Both the body IStream copy and the response IStream are cross-process.
- **Shared buffer beats app:// ~100× per op** (tried the same day, below).

### Windows shared-buffer transport (`TINYJS_SPIKE_PHASE=sb|pgsb1|pgsb2`)

`fetch('/__tiny/spike/sb?mb=64')` makes the launcher `CreateSharedBuffer`
(64 MiB + a 4 KiB header) and `PostSharedBufferToScript` it to the page
(`chrome.webview` "sharedbufferreceived"). A launcher thread spins on a
request counter in the buffer and runs the same `spike_fs` ops in place;
the page spins on the response counter with `Atomics.load`. No IPC per op.
Layout in launcher-win.cc (`spike_sb_thread`), client in
`test/file-handles/app/src/frontend/sbclient.js`; TinyFS takes `{ sb }`.

- The buffer arrives as a plain `ArrayBuffer` (not a SAB). `Atomics.load`/
  `store` on it work, and no other synchronisation was needed: 0 bad pages.
- **It can be transferred to a Worker** (`postMessage(ab, [ab])`): the page's
  copy detaches, and the Worker's still reaches the launcher. So PGlite can
  run in a Worker on it, with no sync XHR at all.
- A round trip with no disk work (stat) is **12–14 µs**, against ~1.2 ms for app://.
- 8 KB pages: 36–39k writes/s and 107–143k reads/s on the main thread; 30k
  writes/s and 143k reads/s in a Worker (app:// 750–940 / 850–910).
- Bulk 50 MB: write 70–78 ms (~700 MB/s), read 41–47 ms (~1.1 GB/s),
  including the copies in and out of the buffer.
- PGlite over it, in a Worker, durable=wal:

  | | app:// sync XHR | shared buffer | macOS app:// |
  |---|---|---|---|
  | initdb (10,754 ops) | 13.3–13.6 s | **1.33 s** | 2.9 s |
  | create + 10k-row insert | 299 ms | 134 ms | 75 ms |
  | single-row commit (fsync) | 2.7 ms | **0.93 ms** | 5.2 ms |
  | reopen after `taskkill /F` | 2.5 s | **0.55 s**, 10,200/10,200 rows | 0.54 s |

Costs and open questions before this could be the real thing:

- **CPU.** The launcher thread busy-spins (pause, then SwitchToThread for
  1 s after the last op, then Sleep(1)), and the page side spins too. Fine
  in a Worker that has nothing else to do, but it freezes the UI on the main
  thread. Sleep(1) polling while idle is ~1,000 wakeups a second, too much
  for a laptop. The real thing needs a doorbell: e.g. the page rings the
  host (postMessage, or one app:// request) only when the host thread has
  parked, and the host stays awake in a short spin window after each op.
  The first op after an idle second waits for a Sleep(1) tick (1–15 ms).
- **Windows only.** WKWebView and WebKitGTK have no shared memory with the
  host, so the API must keep app:// (or sync XHR) as the common transport
  and use this as a Windows fast path behind the same calls.
- **Security.** Anything in that webview's main frame that gets the buffer
  can drive it (the spike posts it to whoever asked, with no gate). The
  host copies the query and lengths before using them (the page can rewrite
  the buffer while the host reads it), and bounds-checks every length
  against the buffer. A real version would post one buffer per granted
  handle or directory, resolve paths against that grant only, and release
  it (`ICoreWebView2SharedBuffer::Close`) on navigation and window close.
  Never post one to a remote/site-wrapper origin.
- Needs WebView2 runtime 1.0.1661+ (`ICoreWebView2_17`); fall back to app:// below that.

### Windows numbers (Windows 11 ARM64 in a VM on Apple Silicon, x64 launcher emulated, Defender on, 2026-12-04)

Treat these as a floor: the VM, the emulated launcher and AV all cost.

300 random 8 KB pages, one at a time (handle cache on):

| Path | writes/s | reads/s |
|---|---|---|
| app:// launcher, async fetch | 750–770 | 850 |
| app:// launcher, Worker sync XHR | 590–760 | 590–675 |
| base64 RPC (today) | 180–250 | 820–960 |
| backend loopback | 185–225 | 500–660 |

Bulk (write + read, verified), 50 MB: app:// 1.3–1.7 s / 0.7–0.8 s;
loopback 0.5 s / 0.13–0.16 s; RPC 10 MB write 9–10 s, read 1.1 s.

PGlite (same workload as macOS, durable=wal):

| | memory | disk, fsync WAL |
|---|---|---|
| open empty folder (initdb) | 1.0 s | 13.3 s (10,754 requests, 44.5 MB) |
| create + 10k-row insert | 27 ms | 299 ms |
| single-row commit | 0.21 ms | 2.7 ms (FlushFileBuffers) |
| indexed lookup | 0.19 ms | 0.16 ms (0 requests) |
| reopen after `taskkill /F` | – | 2.5 s, 10,200/10,200 rows |

initdb is request-bound (10.7k × ~1.2 ms). An app would do it once, or ship
a pre-initialised data folder.

## What the Linux port showed (WebKitGTK 2.52.6, 2026-12-04)

Spike endpoints ported to launcher-linux.cc (`SPIKE(file-handles)`,
`spike_serve` + the `spike_*` helpers above `app_scheme_cb`). Body via
`webkit_uri_scheme_request_get_http_body()`, drained and the disk work done
on a GThreadPool, answered on the main thread. Handles held per path from
the start (`TINYJS_SPIKE_NOCACHE=1` to compare). The same test app runs;
every probe and check passes, pg1/pg2 included.

- **A Blob body SEGFAULTS the launcher.** The crash is inside
  `webkit_uri_scheme_request_get_http_body()` itself, on the main thread
  (gdb, 2026-12-04), so it isn't our thread hop. It's probably the UI
  process resolving a blob reference it has no registry for. The launcher
  can't tell a Blob body from bytes before asking, so ANY app:// endpoint
  that reads bodies lets an app://localhost page crash its own launcher
  with `fetch(…, { method: 'PUT', body: new Blob([…]) })`. The client must
  always send bytes (macOS needs that anyway: a Blob arrives empty there).
  The real API should also require a marker header from its own client
  before reading a body, and should check whether a fixed WebKitGTK exists
  (and file it upstream). The test app skips the Blob probe on Linux;
  `TINYJS_SPIKE_BLOB=1` reproduces the crash.
- ArrayBuffer, Uint8Array and string bodies arrive whole.
- Worker sync XHR to app:// works.
- `TINYJS_SPIKE_COI=1`: the page's response does carry COOP/COEP (the
  page reads them back), but `crossOriginIsolated` stays false and
  `SharedArrayBuffer` is undefined, in the page and in Workers. As on
  macOS: no shared-memory route on WebKit, sync XHR it is.
- **Held handles change nothing here** (ext4, no AV): NOCACHE pages were
  3,571 w/s and 4,478 r/s, cached 3,297–3,448 and 4,348–4,478. The cost is
  WebKit's per-request IPC (~0.25–0.3 ms), not open/close. Hold them anyway
  (the API's tokens map to open files, and Windows needs it).
- Bulk reads through app:// are ~120 MB/s against ~500 MB/s writes;
  that's WebKit pulling the response stream in small chunks. The loopback
  server reads ~2.5× faster on bulk and loses on small requests, as on
  every OS.
- **Floor:** `get_http_body` is 2.40+. Ubuntu 22.04-updates ships 2.50.4
  (checked 2026-12-04), but 22.04 GA had 2.36, and calling the symbol
  directly makes the launcher refuse to LOAD on an un-updated system. The
  spike links it directly (behind `WEBKIT_CHECK_VERSION`, which only
  protects the build); the real API must `dlsym` it and fall back (e.g.
  to the loopback media server) when it's missing.

### Linux numbers (Ubuntu 24.04 ARM64 in a Parallels VM on Apple Silicon, 4 vCPU, native arm64 launcher, 2026-12-04)

300 random 8 KB pages, one at a time (handle cache on):

| Path | writes/s | reads/s |
|---|---|---|
| app:// launcher, async fetch | 3,300–3,450 | 4,350–4,480 |
| app:// launcher, Worker sync XHR | 3,160–3,330 | 3,800 |
| base64 RPC (today) | 620–680 | 1,450–1,500 |
| backend loopback | 920–1,010 | 1,490–1,610 |

Bulk (write + read, verified), 50 MB: app:// 89–222 ms / 340–410 ms;
loopback 170 ms / 150–160 ms; RPC 10 MB write 4.2 s, read 0.66 s.

PGlite (same workload, durable=wal):

| | memory | disk, fsync WAL |
|---|---|---|
| open empty folder (initdb) | 0.91 s | 4.2 s (10,754 requests, 44.5 MB) |
| create + 10k-row insert | 30 ms | 95 ms |
| single-row commit | 0.23 ms | 1.12 ms (fsync) |
| indexed lookup | 0.19 ms | 0.17 ms (0 requests) |
| reopen after `kill -9` | – | 0.89 s, 10,200/10,200 rows |

## Spike endpoints (THROWAWAY: no tokens, fixed root only)

All under the app:// handler, on pages served with `"pageOrigin": "app"`,
marked `SPIKE(file-handles)` in launcher-macos.cc, launcher-win.cc and launcher-linux.cc. Port these exactly so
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

- **Windows (WebView2)**: done, see "What the Windows port showed" above.
  Errors other than the named ones come back as `E<win32 error code>`.
- **Linux (WebKitGTK)**: done, see "What the Linux port showed" above.
  Body via `webkit_uri_scheme_request_get_http_body()` (2.40+). A Blob body
  crashes it, so the client must send bytes.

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
`TINYJS_SPIKE_COI=1`, `TINYJS_SPIKE_NOCACHE=1` (Linux, Windows). Linux only:
`TINYJS_SPIKE_BLOB=1` (run the Blob probe, which crashes the launcher). Windows only: `TINYJS_SPIKE_PHASE=sb` (shared-buffer
bench) and `pgsb1`/`pgsb2` (PGlite over the shared buffer);
`TINYJS_SPIKE_INLINE=1`. Results print as `file-handles: PASS|FAIL|INFO|STEP …`
in the dev console as they happen; each step has a deadline, so a hang
names itself. Use a NEW empty dir per pg1 run. Windows PowerShell:
`$env:TINYJS_SPIKE_DIR='C:\…'; tinyjs dev`. Kill: macOS
`pgrep -x launcher-macos`, Linux `pgrep -x launcher-linux` (see CLAUDE.md
for the rules), Windows `taskkill /F /IM launcher-win.exe`.

## Checklist

- [x] macOS: request bodies, Worker sync XHR, bench, PGlite pg1/pg2 (2026-12-03)
- [x] Windows: port spike endpoints to launcher-win.cc, run bench + pg1/pg2
      (2026-12-04; held handles needed, see above)
- [x] macOS: hold handles open too, and re-measure (2026-12-04): page
      writes +35–60%, everything else unchanged (see "Held handles on macOS")
- [x] Windows: shared-buffer transport (2026-12-04): ~100× app:// per op,
      PGlite initdb 13.3 s → 1.3 s. Needs a doorbell instead of idle polling
- [ ] Windows on real x64/ARM64 hardware with a native launcher (numbers
      above are from a VM with an emulated launcher)
- [x] Linux: port spike endpoints to launcher-linux.cc, run bench + pg1/pg2
      (2026-12-04, ARM64 VM; a Blob body segfaults get_http_body, and the
      symbol needs dlsym before it ships: see above)
- [ ] Linux x86_64 (the spike only ran on the arm64 VM)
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
