# File handles: fast page ↔ disk I/O (#128)

Branch `feat/file-handles`. Started as a spike on 2026-12-03 (macOS only).
**Status 2026-12-04:** API v1 (below) is built on all three platforms
(`native/tiny_files.h` shared by launcher-macos.cc and launcher-linux.cc,
`native/tiny_files_win.h` for launcher-win.cc; client `runtime/tiny-files.js`,
backend `app.files.grant` / `files.*` in bridge.js, types, docs/docs/files.md)
and passes `test/files/` on each (see "The real API on macOS / Windows /
Linux"). The spike endpoints and the spike app (`test/file-handles/`) are
gone; the spike's findings are kept below.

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

## The real API on macOS (2026-12-04)

Built to the v1 spec below. Test app: `test/files/` (see "Running the test
app"). Results on the M-series dev box, macOS 27.2:

- `main` phase: 96/96 PASS — grants and their limits (symlinks never
  followed, `..`/absolute names refused, a file grant can't rename over a
  sibling), the standard handle surface, writables (swap file + atomic
  rename, `abort()`), locks across modes, Worker sync handles,
  `syncDirectory`, `list()`, lazy `getFile`, `url()` with Range,
  FileSystemObserver, and every grant dying on reload.
- `perm-ok` / `perm-cancel`: the native "Allow … to save changes" confirm
  upgrades a read grant / leaves it read (needs a click, or the test hook).
- Speed: 50 MB write 30–49 ms, read 53–90 ms; Worker sync handle 8 KB
  ~5,000 writes/s and ~5,000 reads/s.
- **PGlite 0.3.16** on TinyFS over `syncDirectory` (`pg1`/`pg2`): initdb
  3.1 s (12,516 calls, 44.5 MB), 10k-row insert 89 ms, single-row commit
  5.29 ms (WAL fsync), indexed lookup 0.12 ms; reopen after kill -9 615 ms
  with 10,200/10,200 rows.
- **SQLite WASM 3.54.1, the official npm build, unmodified** (`sq1`/`sq2`):
  `files.install()` in the Worker, then its own `opfs-sahpool` VFS. 10k-row
  transaction 46 ms; autocommit 23–29 ms each = 5–6 `F_FULLFSYNC`s of
  ~3.7 ms (rollback journal, sahpool has no WAL; `synchronous=NORMAL` barely
  helps); reopen after kill -9: all rows, `integrity_check` ok.

Things the build taught (keep):

- **WebKit has its own OPFS in Workers.** If `install()` doesn't take,
  sqlite-wasm silently runs on WebKit's private store
  (`~/Library/WebKit/<app>/WebsiteData/…/FileSystem`) and every test still
  PASSes. The first sq1 run did exactly that. `sq1` now asserts the pool is
  in the app folder.
- **WebKit drops expandos on `navigator.storage`.** `install()` first set
  `getDirectory` on the instance; after sqlite-wasm's init (heavy
  allocation → GC) the wrapper was recreated without it. It now goes on
  `StorageManager.prototype`, and `sq1` checks it survives init.
- **FSEvents keeps an item's "created" flag** on its later events, so a
  rewrite reads as created again. The watcher remembers what it has reported
  (`known`) and only calls the first one `appeared`. Renames come as two
  events with consecutive ids (old path gone, new path present) → one
  `moved`; an unpaired half is `appeared`/`disappeared`. Our `.crswap`
  files are filtered out.
- `join('db', '')` once produced `'db/'` → an empty path segment →
  EINVAL on PGlite's first readdir. Fixed in the client; the TinyFS debug
  trace (`TINYJS_FILES_DEBUG=1`) found it.

## The real API on Windows (2026-12-04, stage 1: over app://)

`native/tiny_files_win.h` is the Windows twin of `tiny_files.h`: same
`tf::` API (grant / revoke_win / upgrade / set_appdir / handle /
watch_open / url_open), same ops and JSON, same error names. Two copies of
the op logic is the price of not refactoring the POSIX header blind (it
can't be built on a Mac from here, and Linux was being ported at the same
time): **a change to an op lands in both.** launcher-win.cc routes
`/__tiny/files/*` and `/__tiny/files.js` in `serve_app` (deferral, disk
work on the thread pool, body copied out on the UI thread first), FGRANT /
FUPGRADE / FAPPDIR on the pipe (exact field counts, as macOS), and revokes
a window's grants and watches on ContentLoading (a new document) and on
its WM_DESTROY. Spike code removed.

How a name is opened (the security core, `open_at`): `NtCreateFile` with
`RootDirectory` = the parent handle, one component at a time, always
`FILE_OPEN_REPARSE_POINT`. A name-surrogate reparse point (symlink,
**junction**, mount point) → ELOOP, never followed. A non-surrogate one
(OneDrive placeholders, dedup) is reopened without the flag and its file id
must match. Names are refused before the kernel sees them: `<>:"|?*` (so no
`:` alternate streams), control chars, trailing dot/space, DOS device names
(`CON`, `nul.txt`…). Renames and deletes go on the handle, POSIX semantics:
`NtSetInformationFile` FileRenameInformationEx with a `RootDirectory` (the
same handle-relative target; kernel32's SetFileInformationByHandle refuses
a RootDirectory, which cost the first run 11 FAILs), the plain classes as
fallback for filesystems without the Ex ones.

Watcher: `ReadDirectoryChangesExW` (extended info, so a removed item still
says file or folder) on a thread per watch, stopped by an event. Renames
pair OLD/NEW within a batch → `moved`; NTFS's repeated MODIFIEDs are folded
per batch; a folder's own MODIFIED is dropped; overflow → `unknown`; a file
watch watches its folder and reports only that name, as the root.

Results (Windows 11 ARM64 VM on Apple Silicon, x64 launcher emulated,
Defender on, `tinyjs dev`):

- `main`: 108/108 PASS. Junctions stand in for the folder symlinks (no
  Developer Mode here, and a junction is what a hostile Windows program
  would plant anyway); the file-symlink check is skipped with an INFO when
  one can't be made. Probes added for Windows, run on every OS: a folder the
  page holds handles into swapped for a link out of the grant (getFile /
  getFileHandle → ELOOP), `one.txt::$DATA`, `one.txt:x`, `CON`, `nul.txt`
  → EINVAL. The move-onto-a-sibling check now uses a real sibling file (it
  used the file symlink).
- 50 MB write 1.05 s, read 1.38 s; Worker sync handle 8 KB ~910 writes/s,
  ~860 reads/s (~1.1 ms a request: WebView2's per-request IPC, as the spike
  measured; stage 2 is for this).
- PGlite `pg1`/`pg2`: initdb 19.4 s (12,517 calls), 10k-row insert 349 ms,
  single-row commit 2.76 ms, reopen after kill 2.9 s, 10,200/10,200 rows.
- SQLite WASM `sq1`/`sq2`: 10k-row transaction 113 ms, autocommit ~26 ms
  (6 flushes of ~1.2 ms), reopen after kill: all rows, integrity ok, pool in
  the app folder.
- `perm-ok` / `perm-cancel` with `TINYJS_TEST_AUTODLG`: PASS (the hook
  still answers dialogs on Windows).
- **Lookalike** (tinyjsapp-examples, PGlite + pgvector): self-test all PASS
  on a 120-photo library (Windows wallpapers, 4× shrunken copies, 90
  generated pictures): observer add/remove, `url()` detail, HNSW plan.
  The one miss, "more like this" 4/5, is a tie: Windows ships
  `ThemeA\img21.jpg` and `Screen\img101.jpg` byte-identical, so the copy's
  nearest neighbour is at distance 0 either way.

### Stage 2: Workers' sync calls over a shared buffer (2026-12-04)

`FilesChan` in launcher-win.cc, `chanCall` in runtime/tiny-files.js (the
layout comment is in both; the offsets must match).

- **One channel per Worker, not per grant.** A request carries its grant
  token and runs through `tf::handle` with the window's id, the same check
  as app://, so a channel gives a page nothing it doesn't already have. The
  page (top-level app://localhost document only; the launcher checks the
  webview's source too) keeps one ready: getDirectory / fromGrant / the
  pickers / fromDrop wait for it (≤ 1 s, then app:// for good), forWorker()
  puts it in `transfer` and makes the next in the background. At most 8 per
  window; closed with the window's grants (navigation, reload, close).
- **Doorbell.** The launcher thread spins ~20 ms after a request, then
  parks on an event and sets STATE = parked. A request that finds it
  parked rings with one app:// request (`op=bell`, ~1 ms). The Worker
  stores REQ then reads STATE; the thread stores STATE then reads REQ:
  one sees the other. Still parked 200 ms after a request: ring again. No
  timeout on an answer (an fsync can take seconds); a closed channel
  (STATE = closed, or the buffer detached) → EREVOKED.
- **A copy is not a channel.** Posted without its transfer list, the
  buffer arrives as a copy nobody answers: the Worker pings it with a 1 s
  deadline before using it.
- **SQLite WASM never calls fromMessage**, so the Worker module takes a
  channel from any forWorker() message it receives (top level or one level
  down) in its own `message` listener, which runs before the Worker's.
  The app still has to send one: test/files' sq phase now does.
- Answers bigger than the buffer (8 MiB): reads and writes go in pieces;
  a JSON answer that doesn't fit (a huge `list`) is asked again over
  app://.

Results, same VM:

| | app:// | shared buffer |
|---|---|---|
| Worker sync handle, 8 KB pages | ~910 writes/s, ~860 reads/s | 54–88k writes/s, 45–52k reads/s |
| PGlite initdb (12,517 calls) | 19.4 s | **2.1–2.8 s** |
| PGlite single-row commit | 2.76 ms | **0.35–0.38 ms** |
| PGlite reopen after kill | 2.9 s | 0.66 s, 10,200/10,200 rows |
| SQLite autocommit (synchronous=FULL) | 26.8 ms | **1.4–1.8 ms** |
| SQLite indexed lookup | 2.1 ms | 0.05 ms |
| Lookalike, index 120 photos | 3.9 s | 3.3 s (now mostly decoding) |

main 108/108 (eight runs), pg1/pg2, sq1/sq2, perm-ok/perm-cancel all pass;
Lookalike as before.

Also fixed on the way, in stage 1's watcher: observe() resolved before the
first ReadDirectoryChangesExW was queued, so a change right after it was
lost (a new file read as "modified"). The watch op now waits for it.

## The real API on Linux (2026-12-04)

launcher-linux.cc includes the same `native/tiny_files.h` as macOS (one
copy of the POSIX op logic). Around it:

- **Routes** in `app_scheme_cb`: `/__tiny/files/<op>` → `files_serve`,
  `/__tiny/files.js` → `files_module`. The window is
  `files_winid_strict(webkit_uri_scheme_request_get_web_view(req))`, which
  is "" (→ 403) for a view that isn't ours, never "main" by default. Worker
  requests carry their page's webview (seen: every Worker phase passes).
  Disk work on a GThreadPool, answered on main (`files_finish`).
- **Request body:** `webkit_uri_scheme_request_get_http_body` is
  `dlsym`'d (`files_get_body_fn`), so the launcher still LOADS on a
  WebKitGTK < 2.40; there, a write answers `ENOTSUP` → NotSupportedError
  (the spec's loopback fallback isn't built: every updated 22.04+ has
  2.50). The body is read only after the token is checked as a live grant
  of that window (`tf::grant_for`), so a page needs a real token before a
  Blob body can reach the crash in get_http_body. Probed like a hostile
  page: Blob bodies with no token / a guessed one / junk → 403 / EREVOKED,
  launcher alive. `appdir` takes no body and skips both.
- **Reads** stream from the held fd through `TfPreadStream`, a
  GInputStream that preads [at, at+len) (the fd's offset is shared with
  the page's sync handle, so never read()/seek it). url reads get the Range
  rules (206/416) on the same stream.
- **url() in media elements:** WebKitGTK's media stack can't load app://
  at all (#123), and tiny.js points media src at the loopback media server.
  So `media_srv_cb` serves `/__tiny/files/u/<utok>/<name>` too, through
  `tf::url_win` + `tf::url_open` (the url token names its window; the
  server's secret already limits it to app pages). Probed: a WAV written
  through tiny.files plays from `handle.url()` (loadedmetadata, 1.00 s).
- **Grants** die on `WEBKIT_LOAD_COMMITTED` and in `on_secwin_destroy`
  (`tf::revoke_win` + `files_unwatch_win`). FGRANT / FUPGRADE / FAPPDIR in
  `handle_line`, F* answered from a detached thread, exact field counts.
- **Watcher:** one inotify fd, read on the main loop (`g_unix_fd_add`). A
  recursive watch adds a wd per folder and more as folders appear or move
  in (a folder moved inside the tree keeps its wd; its path is updated).
  Records batch for 50 ms; MOVED_FROM/MOVED_TO pair by cookie → `moved`; a
  `.crswap` (our writable) renamed onto a file → `modified`; an unpaired
  MOVED_FROM at flush → `disappeared`; repeated `modified`s fold;
  IN_Q_OVERFLOW → `unknown`; the root deleted/moved → `errored`. inotify
  gives one wd per inode across watches, so a wd is only removed when no
  other watch uses it.
- Linux says ENOTDIR, not ELOOP, for a symlink under
  `O_DIRECTORY|O_NOFOLLOW`: `tf::resolve` now checks and names it ELOOP (the
  link was never followed either way; only the error name was off).
- `TINYJS_TEST_AUTODLG` now also answers tiny.dialog's alert / confirm /
  prompt and the in-process file chooser (not a portal one), so perm-ok /
  perm-cancel run headless here.

Results (Ubuntu 24.04 ARM64 Parallels VM, 4 vCPU, WebKitGTK 2.52.6,
`tinyjs dev`):

- `main`: 109/109 PASS. 50 MB write 83 ms, read 497 ms (WebKit pulls
  response streams in small chunks, as the spike saw); Worker sync handle
  8 KB ~2,900 writes/s, ~2,400 reads/s.
- `perm-ok` / `perm-cancel` via `TINYJS_TEST_AUTODLG`: PASS.
- PGlite `pg1`/`pg2`: initdb 6.4–6.8 s (12,514 calls), 10k-row insert
  128 ms, single-row commit 1.71 ms; reopen after kill -9 1.1 s,
  10,200/10,200 rows.
- SQLite WASM `sq1`/`sq2`: 10k-row transaction 57–70 ms, autocommit
  7–13 ms (6 fsyncs); reopen after kill -9: all rows, integrity ok, pool in
  the app folder.
- **Lookalike** (tinyjsapp-examples, PGlite + pgvector): self-test 9/9 PASS
  on a 122-photo library (Ubuntu wallpapers, 10 shrunken copies, 2 yellow
  pictures, 96 generated), fresh (indexed in 1.6 s) and reopened (0 new,
  166 ms).

## Spike endpoints (REMOVED 2026-12-04; the record of what they were)

All under the app:// handler, on pages served with `"pageOrigin": "app"`,
marked `SPIKE(file-handles)`. All three launchers now have the real API
instead, and the spike app is deleted. Root = `$TINYJS_SPIKE_DIR`; refuse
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
  Replaced by the real API: the spike code is gone, so `test/file-handles/`
  no longer runs there.
  Errors other than the named ones come back as `E<win32 error code>`.
- **Linux (WebKitGTK)**: done, see "What the Linux port showed" above.
  Body via `webkit_uri_scheme_request_get_http_body()` (2.40+). A Blob body
  crashes it, so the client must send bytes.

## Running the test app

The real API (`test/files/`, every OS):

```sh
node test/files/fetch-pglite.mjs    # once each: vendor/ is gitignored
node test/files/fetch-sqlite.mjs
cd test/files/app
TINYJS_FILES_DIR=/new/empty/dir tinyjs dev                       # main phase (reloads itself once)
TINYJS_FILES_PHASE=pg1 TINYJS_FILES_DIR=… tinyjs dev              # PGlite: until "files: KILLME", then kill -9
TINYJS_FILES_PHASE=pg2 TINYJS_FILES_DIR=<same> tinyjs dev         # reopen + verify
TINYJS_FILES_PHASE=sq1 / sq2                                      # the same for SQLite WASM
TINYJS_FILES_PHASE=perm-ok / perm-cancel                          # shows a confirm: click Allow / Don't Allow
TINYJS_FILES_PHASE=hand                                           # by hand: the pickers and a drop (hand1: just the multi-select)
```

A built app (`tinyjs build`, run `dist/<App>.app/Contents/MacOS/<name>`)
drops every TINYJS_* variable, so there use FILES_TEST_PHASE and
FILES_TEST_DIR instead.

Lines print as `files: PASS|FAIL|INFO|KILLME …`. Also
`TINYJS_FILES_DURABLE=none|wal|all` and `TINYJS_FILES_DEBUG=1` (TinyFS
trace). A dev launcher is a temp copy named after the app, so kill
`tinyjs dev`'s child processes by pid, not `pgrep -x launcher-macos`.

Results print as `files: PASS|FAIL|INFO|STEP …` in the dev console; each
step has a deadline, so a hang names itself. Use a NEW empty dir per pg1 /
sq1 run. Kill: macOS by pid (see above), Linux `pgrep -x launcher-linux`
(see CLAUDE.md for the rules), Windows `taskkill /F /IM launcher-win.exe`.
Linux, headless perm phases: `TINYJS_TEST_AUTODLG=ok|cancel`. On this VM
node isn't on the host: run the fetch scripts in `node:22-slim` (docker).

## What it's for (release notes, docs, tests)

Pages get the browser's File System API on real files, fast. Beyond
PGlite:

- **Databases in the page:** SQLite WASM (official build, `opfs-sahpool`)
  and wa-sqlite unmodified; PGlite (with pgvector) through a small adapter;
  DuckDB-WASM querying big Parquet/CSV on disk without loading them.
- **Media:** WebCodecs + mp4-muxer/webm-muxer recording straight to a file;
  ffmpeg.wasm transcoding big files; long audio recordings appended from a
  Worker; `<video>`/`<audio>` seeking big local files via `url()`.
- **AI models:** transformers.js / WebLLM / ONNX weights (GBs) kept as
  files in the app folder, loaded fast, not stuffed into IndexedDB.
- **Folders of files:** notes vaults and editors (open a folder, list it
  with metadata in one call, atomic saves, watch for outside changes);
  isomorphic-git on a real repo; photo/media managers (thumbnails, EXIF
  from a range read, sidecar files).
- **Save in place:** "Save" writes back to the file the user opened
  (`showSaveFilePicker` + `createWritable`, as browser-fs-access does).
- **Big files:** downloads via `response.body.pipeTo(await
  h.createWritable())`; log and hex viewers on huge files with range reads
  and following a growing log; zip.js/libarchive reading archives lazily
  and unpacking to disk.
- **Games:** save files, mod folders, asset packs.
- **Drag a folder in** and work on it, with what changes outside the app
  showing up live.

Test plan after the first macOS pass, in order: SQLite WASM opfs-sahpool
unmodified (the conformance check that counts); the applicable WPT `fs/`
tests; DuckDB-WASM on a big Parquet via `url()`; mp4-muxer writing a
WebCodecs recording via `createWritable`; PGlite/TinyFS. Later:
ffmpeg.wasm, transformers.js model loading on Windows, isomorphic-git.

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
- [x] Decide the API from all three results (below), then replace the spike
      endpoints with it on macOS (2026-12-04, "The real API on macOS")
- [x] Types (tiny.d.ts), docs/docs/files.md, api-map (2026-12-04)
- [x] FileSystemObserver on macOS (FSEvents), page only (2026-12-04)
- [x] SQLite WASM unmodified on `install()` + opfs-sahpool (2026-12-04)
- [x] Windows: replace the spike endpoints with the real API
      (tiny_files_win.h), ReadDirectoryChangesW (2026-12-04, "The real API
      on Windows")
- [x] Windows: the shared buffer as the Worker transport, with a doorbell
      (2026-12-04, "Stage 2")
- [x] Linux: the real API on tiny_files.h (dlsym for the request-body
      symbol), inotify watcher (2026-12-04, "The real API on Linux")
- [x] Run `test/files` (main, pg1/pg2, sq1/sq2, perm-*) on Windows and Linux;
      tick TODO-verify.md (Windows and Linux arm64 2026-12-04)
- [x] Delete `test/file-handles/` (the spike app) once both are ported
      (2026-12-04; no SPIKE code left in any launcher)
- [ ] Linux on WebKitGTK < 2.40: writes answer NotSupportedError. Build the
      loopback-server fallback for writes only if someone needs it
- [ ] FileSystemObserver in Workers (needs a push channel into a Worker)
- [ ] CHANGELOG entry (use "What it's for" for the release notes)
- [ ] Example app in tinyjsapp-examples using TinyFS on the real API
      (PGlite + pgvector, branch feat/file-handles there).

## API v1 (draft spec, 2026-12-04 — agree before building)

Decisions so far: follow the browser's File System API (WHATWG File System
+ File System Access) wherever it has an answer; add tinyjs extensions only
where it doesn't (sync directory ops, which PGlite needs). The Windows
shared buffer is in v1. The PGlite adapter stays out of tinyjs.

### Where access comes from (the page never names a path it wasn't given)

1. **The app's own folder, always:** `tiny.files.getDirectory()` → the
   directory handle for `<app data>/files/` (created on first use). It's
   the counterpart of `navigator.storage.getDirectory()` (OPFS), but real
   files on disk. It's a subfolder, so store.json and the rest of the data
   folder stay out of reach.
2. **What the user picks:** `tiny.files.showOpenFilePicker(opts)`,
   `showSaveFilePicker(opts)`, `showDirectoryPicker({ mode })`, with the
   standard option shapes (`types: [{ description, accept }]`, `multiple`,
   `suggestedName`, `mode: 'read' | 'readwrite'`). The launcher runs the
   dialog and records the grant itself, so a page can't forge one. The
   user choosing IS the permission, as in the browser.
3. **What the backend hands over:** `app.files.grant(win, path, { kind:
   'file' | 'directory', mode })` → an id; the page turns it into a handle
   with `tiny.files.fromGrant(id)`. For recent-files lists, CLI args, files
   opened via the OS, and re-granting a remembered folder after a restart.

No tinyjs.json folder list. An XSS in the page reaches the app's own
folder plus what the user picked this session, the same blast radius as
a browser tab. Grants are per window; a reload or navigation drops them
(re-pick, or the backend re-grants). Persistent grants come later.
Drops count as a user pick too (`fromDrop`, below).

### Standard surface

- `FileSystemHandle`: `kind`, `name`, `isSameEntry()`,
  `queryPermission()`/`requestPermission()` (report the grant's mode;
  no upgrade prompts in v1).
- `FileSystemDirectoryHandle`: `getFileHandle(name, { create })`,
  `getDirectoryHandle(name, { create })`, `removeEntry(name, { recursive })`,
  `resolve(handle)`, `entries()`/`keys()`/`values()`/`for await`.
- `FileSystemFileHandle`: `getFile()` → `File`;
  `createWritable({ keepExistingData })` → `FileSystemWritableFileStream`
  (`write(data | { type: 'write' | 'seek' | 'truncate', … })`, `seek`,
  `truncate`, `close`, `abort`; writes go to a swap file that replaces the
  original atomically on `close`, as in the spec); `move(dir?, name)`;
  `createSyncAccessHandle()` (Worker only): `read(buf, { at })`,
  `write(buf, { at })`, `truncate(n)`, `getSize()`, `flush()`, `close()`.
  One sync handle per file at a time (the spec's exclusive lock).
- Errors are `DOMException`s with the spec's names (`NotFoundError`,
  `TypeMismatchError`, `InvalidModificationError`,
  `NoModificationAllowedError`, `NotAllowedError` for a revoked or
  read-only grant), plus `.errno` (`'ENOENT'` …) as an extension.
- Names follow the spec: no `/`, `\`, `.` or `..`.
- Opt-in `tiny.files.install()` sets `window.showOpenFilePicker` & co. AND
  `navigator.storage.getDirectory()` (→ the app's own folder), in the page
  and, via the Worker module, in Workers. Libraries written for the standard
  (SQLite WASM `opfs-sahpool`, DuckDB-WASM, mp4-muxer, zip.js,
  browser-fs-access) then run unmodified on real files. Not by default: on
  Windows, WebView2 has its own native versions.
- Fidelity is the point, so: sync handles match the spec exactly (return
  values, `at`, exclusive lock); `createWritable()` returns a real
  `WritableStream` subclass (`pipeTo` works) with `seek`; run the applicable
  web-platform-tests `fs/` suite against it.
- Locks live in the launcher per file, not per window: two windows opening
  the same SQLite file hit the same exclusive lock.
- Offsets and sizes are 64-bit everywhere (video and model files pass 4 GB).
- No symlinks (the standard has none).

### Reading big files: eager and lazy

- `getFile()` (standard): one fetch, the whole file in memory, a real
  `File`. Works everywhere a Blob does (`createObjectURL`, `FormData`, …).
- `getFile({ lazy: true })` (extension): a `File`-shaped object (`name`,
  `size`, `type`, `lastModified`, `slice()`, `arrayBuffer()`, `text()`,
  `bytes()`, `stream()`) that reads only the ranges asked for, over Range
  GETs. `slice()` is lazy too; `stream()` reads in chunks. It is NOT a real
  `Blob` (JS can't make one lazily), so `instanceof Blob` is false; pass
  it to anything that needs a real Blob via `await f.slice(a, b).blob()`.
- Range reads are the bridge for existing libraries (DuckDB httpfs, zip.js
  HttpRangeReader, media elements), so `url()` is a main feature: proper
  Range, usable from a Worker as well as the page.
- `handle.url()` (extension): an app:// URL for that file, valid while the
  grant lives, for `<video>`/`<audio>`/`<img>` src. The launcher serves
  Range on it already, so media seeks without loading the file. A
  media element can't send headers, so the URL carries its own token:
  read-only, that one file, revoked with the grant (never the grant's
  own token in a URL).

### Extension: listing with metadata

`entries()` gives names only, so a 5,000-note vault would cost 5,000 more
requests to stat. `dir.list({ stat: true, recursive: true })` →
`[{ path, kind, size, mtime }]` in one request (streamed in pages if huge).

### Watching: copy FileSystemObserver (Chromium's draft)

```js
const obs = new tiny.files.FileSystemObserver((records, observer) => {
  for (const r of records) r.type /* appeared | disappeared | modified | moved | unknown | errored */,
    r.root, r.changedHandle, r.relativePathComponents, r.relativePathMovedFrom;
});
await obs.observe(dirOrFileHandle, { recursive: true });
obs.unobserve(handle); obs.disconnect();
```

- Shape copied from the WICG explainer, so code moves over if WebKit ships
  it. `install()` sets `window.FileSystemObserver` too.
- The launcher watches (FSEvents on macOS, ReadDirectoryChangesW on
  Windows, inotify on Linux: one watch per directory for `recursive`, plus
  new ones as directories appear) and pushes records over the existing
  event channel to the window that owns the grant. Watches end with the grant.
- `unknown` means "events were dropped, rescan" (FSEvents
  MustScanSubDirs, a ReadDirectoryChangesW buffer overflow, IN_Q_OVERFLOW).
  Say so in the docs: apps must handle it.
- Coalesce: FSEvents batches by latency; send records in batches, not one
  push per event.
- Built on macOS 2026-12-04 (FSEvents, file events, 50 ms latency, one
  stream per observe; a file is watched through its folder). Page only:
  a Worker gets NotSupportedError for now.

### Drops: `tiny.files.fromDrop(event)` (v1)

Handles for files/folders dropped on the window, like
`DataTransferItem.getAsFileSystemHandle()`. The launcher records the grant
from the native drop (the page can't forge one), mode `read` unless the
app asks for `readwrite` in the call.

### Extension: sync directory ops (Worker only)

The standard has no synchronous directory operations, and Emscripten
filesystems (PGlite) need them. OPFS adapters work around that with
preallocated file pools; we don't have to.

```js
const d = tiny.files.syncDirectory(dirHandle);   // Worker only, throws on the main thread
d.stat(path)        // { kind, size, mtime, mode }
d.readdir(path)     // names
d.mkdir(path); d.rmdir(path); d.unlink(path); d.rename(from, to)  // rename replaces, as POSIX
const h = d.open(path, { create });  // a FileSystemSyncAccessHandle-shaped object
```

Paths are relative to the directory, `/`-separated, each segment following
the name rules. This is what TinyFS sits on.

### Workers

Handles have to cross to a Worker, but ours are JS objects and lose their
class through `postMessage`. So:
`const msg = await tiny.files.forWorker(handle); worker.postMessage(msg, msg.transfer)`
in the page (on Windows `transfer` carries the shared buffer), and in the
Worker `import { files } from '/__tiny/files.js'` (served by the launcher)
then `files.fromMessage(msg)` → the handle.

### Threads and blocking (answer to "is it OK on the UI thread?")

- The launcher's own UI thread does no disk work: it hands each request to
  a worker pool and answers on return. (Windows must copy the request
  body out on the UI thread: microseconds for a page, a few ms for 50 MB.)
- **The page's main thread:** the async (`await`) API never blocks it.
  Each call costs latency, not frozen UI (~0.2 ms macOS/Linux, ~1.2 ms
  Windows a round trip), so many tiny calls are slow but the page stays
  responsive. Issue them in parallel or batch them.
- **Sync calls block the thread they run on** for the call's duration.
  That's why the standard limits `createSyncAccessHandle` to Workers, and
  we do the same for every sync call (and the Windows buffer, whose page
  side spins).
- Docs advice: async on the main thread for ordinary file work; a Worker
  for databases and heavy I/O. PGlite always runs in a Worker (it needs
  sync I/O, and its query CPU then stays off the UI too).

### Transport

- **All OSes:** app:// requests to `/__tiny/fs/<op>` carrying header
  `X-Tiny-Files: <token>` (keeps tokens out of URLs; it also marks requests
  from our client, so the launcher reads a body only when it's present: see
  the Linux Blob crash). Async calls use `fetch`; sync calls in a Worker use
  sync XHR. Ops are the spike's `fs/` set plus open/close/lock. The launcher
  holds an fd per open handle.
- **Windows fast path (v1, small ops and bulk):** sync handles and `syncDirectory` in a Worker
  use a shared buffer per grant, posted to the page and passed on by
  `forWorker`. Fall back to app:// below WebView2 1.0.1661.
  - Doorbell, not polling: after each op the host spins briefly, then
    parks on an event and sets a "parked" flag in the buffer. A client that
    sees the flag rings with one app:// request.
  - Ops bigger than the buffer are chunked. The buffer is `Close()`d on
    revoke.
- **Bulk on Windows matters** (model weights, video): app:// bulk was
  30–70 MB/s in the VM. The shared buffer carries big transfers in chunks
  too, and `getFile()`/`url()` reads get a fast path there.
- **Linux:** `dlsym` `webkit_uri_scheme_request_get_http_body`; when it's
  missing (WebKitGTK < 2.40), writes go through the app's loopback media
  server, with the same token.
- Only on pages served from `app://localhost/` (`"pageOrigin": "app"`). On
  `file://` pages the calls throw `NotSupportedError` with a pointer to the setting.

### Security (same weight as the site-wrapper `api` gate)

- Tokens: 128-bit random, bound to (webview, grant), checked on every
  request, revoked on navigation and window close. Worker requests come
  through the same webview's handler (seen on all three OSes).
- Resolve under the grant without following symlinks out of it, including
  one swapped in AFTER the grant: walk with `openat` + `O_NOFOLLOW` (macOS
  `O_NOFOLLOW_ANY`, Linux `openat2` `RESOLVE_BENEATH`); on Windows, check
  `GetFinalPathNameByHandle` is still under the root after opening. A file
  grant allows that file only. Read grants refuse writes.
- Never for remote or site-wrapper origins unless the `api` gate lists `files`.
- Responses: `application/octet-stream`, `X-Content-Type-Options: nosniff`,
  `Content-Security-Policy: sandbox`; never a document.
- The client never sends a Blob (it converts to bytes); the launcher only
  reads bodies that carry `X-Tiny-Files`. A hostile script can still crash
  WebKitGTK with a Blob to any body-reading app:// URL: report it upstream.
- Windows buffer: one per grant, the host copies lengths/paths out before
  use and bounds-checks them, posted only to the window holding the grant.
- Verify like a hostile page: a guessed token, another window's token, a
  token after navigation, an iframe on another origin, `..`/symlink
  escapes, a symlink swapped in mid-session, writes on a read grant.

### Open questions

- Decided: `tiny.dialog.*` pickers do NOT mint grants. They stay
  path-only for the backend; the handle pickers are the page's route.
- Decided: `getFile()` comes both ways (see "Reading big files").
- Persistent grants (handles in IndexedDB, as browsers allow) — later.
