# File handles spike (#128)

Measures binary page ↔ disk paths and runs PGlite on real files through
the launcher's app:// handler. Everything, including the endpoint spec, the
per-OS notes and the macOS numbers, is in ../../TODO-file-handles.md.

```sh
node test/file-handles/fetch-pglite.mjs     # once
cd test/file-handles/app && TINYJS_SPIKE_DIR=/empty/dir tinyjs dev
```

- `app/src/backend/main.js`: base64 RPC + loopback server paths, ground-truth digests.
- `app/src/frontend/app.js`: probes, bulk + 8 KB page benchmarks.
- `app/src/frontend/worker.js`: the same through Worker sync XHR.
- `app/src/frontend/tinyfs.js`: PGlite filesystem on `/__tiny/spike/fs/`.
- `app/src/frontend/sbclient.js`, `sb-worker.js`: Windows shared-buffer transport (phases `sb`, `pgsb1`, `pgsb2`).
- `app/src/frontend/pg-worker.js`: PGlite pg1 (create, write, then kill) / pg2 (reopen, verify).
