# Can a non-app page become a file:// document? (#30.7)

The launchers turn on file-access-from-file-URLs and universal-access-from-
file-URLs (Vite's `crossorigin` module scripts need them). WebKit applies
both only to `file://` documents, so this checks that a wrapped `http` page
can't become one.

1. In this folder: `python3 -m http.server 8765 --bind 127.0.0.1`
2. A scratch app with `"url": "http://127.0.0.1:8765/wrapfile.html"` in
   tinyjs.json (no `"api"`), run with `tinyjs dev`.
3. Read `"wf"` and `"wfnav"` from its store.json after about 8 s.

Expected: `wf.fetch` is an error, there's no `wf.iframe` (the frame never
loads), and `wfnav` is still the `http://…/wrapfile.html` URL.

## Universal access: do both windows get it? (#99)

`universal/run.sh [launcher…]` (macOS) serves `universal/www/` on
127.0.0.1:8766 with no CORS headers, then runs `universal/app`: the main
`file://` page and a `win.open` secondary each try a `fetch`, an XHR,
reading an http iframe's document, and `getImageData` on a no-CORS image.
Two windows open for a few seconds and close on their own.

Expected: every line `ok` for both `main` and `kid`. Built without
`allowUniversalAccessFromFileURLs`, all four cross-origin checks are `err`
in both windows (`local` stays `ok`), so this does tell the two apart.

#99 said main never gets the flag, because `enable_file_access` sets it
on `wv.configuration`, which is a copy, and a readback on that copy says
`NO`. Measured on macOS 27.2 (2026-12-13): main has it all the same, even
with no secondary ever opened. Trust this behaviour test, not a readback
of the configuration.
