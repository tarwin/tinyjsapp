---
title: "files"
---

# files

<p class="tagline">The browser's File System API, on real files</p>

`tiny.files` gives the page the browser's File System API (`FileSystemFileHandle`, `createWritable()`, `createSyncAccessHandle()` and the rest), but the files are real files on disk, and reads and writes go straight through the launcher, not through the backend. It's fast enough to run a database in the page: PGlite (Postgres) and SQLite WASM keep their data in a normal folder.

It needs [`"pageOrigin": "app"`](./config#pageOrigin): the page has to be served from `app://localhost/`. On other pages the calls throw `NotSupportedError`.

On Linux, writes need WebKitGTK 2.40 or newer (any updated Ubuntu 22.04 or later has it). On an older WebKitGTK, reads work and writes fail with `NotSupportedError`.

```js
const dir = await tiny.files.getDirectory();            // the app's own folder
const file = await dir.getFileHandle('notes.md', { create: true });

const w = await file.createWritable();
await w.write('# hello\n');
await w.close();                                       // replaces the file atomically

const text = await (await file.getFile()).text();
```

## what the page can reach {#access}

The page never names a path it wasn't given. Handles come from:

- **The app's own folder:** `tiny.files.getDirectory()`, which is `files/` inside the app's [data folder](./backend). It's always available, in the page and in Workers. It's the counterpart of the browser's `navigator.storage.getDirectory()`.
- **What the user picks:** `showOpenFilePicker()`, `showSaveFilePicker()`, `showDirectoryPicker()`. The backend runs the native panel, so the page gets exactly what the user chose. Cancelling rejects with `AbortError`.
- **What the user drops or opens with the app:** `tiny.files.fromDrop(path)` for a path from [`tiny.win.onDrop`](./window) or an `open-files` event, and only those paths.
- **The backend:** `app.files.grant(win, path, opts)` resolves to a token the page opens with `tiny.files.fromGrant(token)`. Use it for a recent-files list, a folder the app remembers between runs, or files outside the app's folder.

Access belongs to one window and ends when its page reloads, navigates or closes. Symlinks inside a granted folder are never followed, so a link can't lead out of it.

```js
// backend
export const api = {
  async openLibrary(_p, app, meta) {
    return app.files.grant(meta.window, '/Users/me/Music', { kind: 'directory', mode: 'read' });
  },
};

// page
const music = await tiny.files.fromGrant(await tiny.api.call('openLibrary'));
```

A read grant asked to write (`createWritable()`, or `requestPermission({ mode: 'readwrite' })`) shows a native confirm: "Allow *app name* to save changes to …?". `showSaveFilePicker()` and `showOpenFilePicker({ mode: 'readwrite' })` grant write access up front.

## the standard parts {#standard}

The handles follow the spec, and errors use the spec's names (`NotFoundError`, `TypeMismatchError`, `InvalidModificationError`, `NoModificationAllowedError`, `NotAllowedError`), with an extra `.errno` (`'ENOENT'`, …).

- Directories: `getFileHandle(name, { create })`, `getDirectoryHandle(name, { create })`, `removeEntry(name, { recursive })`, `resolve(handle)`, and `entries()` / `keys()` / `values()` with `for await`.
- Files: `getFile()`, `createWritable({ keepExistingData })`, `createSyncAccessHandle()` (Workers only), `move(name)` / `move(dir, name)`.
- A writable is a real `WritableStream`. It writes to a swap file beside the original, and `close()` replaces the original in one step (`abort()` throws the changes away), so `response.body.pipeTo(await file.createWritable())` saves a download.
- Sync access handles take a lock: `'readwrite'` (the default) is exclusive across the whole app, every window included. `'read-only'` and `'readwrite-unsafe'` can be open more than once at a time.

To run code written for the browser's API unchanged, call `tiny.files.install()`. It sets the standard globals (`FileSystemFileHandle`, the pickers in a page) and makes `navigator.storage.getDirectory()` return the app's folder.

## extras {#extras}

- `dir.list({ stat: true, recursive: true })` returns a whole listing in one request, with `path`, `kind`, `size` and `lastModified`. `entries()` costs a request per entry to find sizes.
- `file.getFile({ lazy: true })` returns a `File`-shaped object that reads only the ranges asked for (`slice()`, `arrayBuffer()`, `text()`, `stream()`). It isn't a real `Blob`, so `instanceof Blob` is false. Call `.blob()` where one is needed.
- `file.url()` returns an `app://` URL for the file: read-only, with byte ranges, valid while the grant lives. Use it for a `<video>` or `<img>` `src`, or with a library that reads over HTTP ranges.
- `handle.remove({ recursive })` deletes the entry itself.

## watching for changes {#watch}

`tiny.files.FileSystemObserver` follows Chromium's `FileSystemObserver`, so it reports changes made outside the app too: an editor saving a file, a sync client, a script.

```js
const obs = new tiny.files.FileSystemObserver((records) => {
  for (const r of records) {
    // r.type: 'appeared' | 'disappeared' | 'modified' | 'moved' | 'unknown' | 'errored'
    console.log(r.type, r.relativePathComponents.join('/'), r.relativePathMovedFrom);
  }
});
await obs.observe(dir, { recursive: true });   // or a file handle
// later: obs.unobserve(dir), or obs.disconnect()
```

Records come in batches. `'unknown'` means the system dropped events (too many at once), so list the folder again. `'errored'` means the watched entry itself went away. A rename inside the watched folder is `'moved'`, with `relativePathMovedFrom`. A move in or out of it is `'appeared'` or `'disappeared'`. Watching works in the page, not in Workers yet, and stops with the grant.

## workers {#workers}

Sync calls block the thread they run on, so, as in the browser, `createSyncAccessHandle()` only works in a dedicated Worker. Async calls never block the page: each one costs a fraction of a millisecond of latency, not frozen UI.

Handles lose their class when they go through `postMessage`, so send `tiny.files.forWorker(handle)`:

```js
// page
const dir = await tiny.files.getDirectory();
const msg = tiny.files.forWorker(dir);
worker.postMessage(msg, msg.transfer);
```

Always pass `msg.transfer`. On Windows it carries a buffer shared with the launcher, and a Worker that has one makes its sync calls through it, about 13 µs a call instead of about 1 ms (PGlite starts several times faster, SQLite commits ten times faster). A Worker that only uses `navigator.storage.getDirectory()` (SQLite WASM after `install()`) still gets the fast path from any `forWorker()` message it receives, so send it one. Each message takes one buffer, so post it once. Without one, and on macOS and Linux, the same calls go over `app://`.

```js
// worker (type: 'module')
import { files } from '/__tiny/files.js';     // served by the launcher

onmessage = async (e) => {
  const dir = files.fromMessage(e.data);
  const h = await (await dir.getFileHandle('data.bin', { create: true })).createSyncAccessHandle();
  h.write(new Uint8Array([1, 2, 3]), { at: 0 });
  h.flush();
  h.close();
};
```

`files.syncDirectory(dir)` adds blocking directory operations by path (`stat`, `readdir`, `mkdir`, `rename`, `unlink`, `open`, `readFile`, `writeFile` …). The standard has none, and filesystems compiled with Emscripten need them. The [PGlite adapter](#pglite) is built on it.

## databases in the page {#databases}

A database compiled to WASM runs in a Worker and keeps its files in a folder through sync handles. SQLite WASM and PGlite both survive the app being killed mid-write: every committed row is there when it opens again.

**SQLite WASM** (the official build) works unmodified with its `opfs-sahpool` storage, after `tiny.files.install()` in the Worker. On Windows, post that Worker any `forWorker()` message too, so its calls take the fast path (see [workers](#workers)).

### PGlite {#pglite}

[PGlite](https://pglite.dev) (Postgres, with extensions such as pgvector) needs a small filesystem adapter: [`tinyfs.js`](https://github.com/tarwin/tinyjsapp-examples/blob/main/lookalike/src/frontend/tinyfs.js), about 140 lines on `files.syncDirectory()`. It isn't part of tinyjs. Copy it into your app, and point its `BaseFilesystem` import at your copy of PGlite's `dist/fs/base.js`:

```js
// worker (type: 'module')
import { PGlite } from './vendor/pglite/index.js';
import { vector } from './vendor/pglite/vector/index.js';
import { files } from '/__tiny/files.js';
import { TinyFS } from './tinyfs.js';

const dir = await (await files.getDirectory()).getDirectoryHandle('postgres', { create: true });
const db = await PGlite.create({ fs: new TinyFS(dir), extensions: { vector } });
await db.exec('CREATE EXTENSION IF NOT EXISTS vector');
```

[Lookalike](https://github.com/tarwin/tinyjsapp-examples/tree/main/lookalike) is a whole app built this way: a photo library with "more like this", colour search and a near-duplicate finder on pgvector HNSW indexes, and `scripts/vendor-pglite.mjs` to copy PGlite's browser files out of `node_modules`.

For a database only the backend uses, [`tjs:sqlite`](./sqlite) is simpler.
