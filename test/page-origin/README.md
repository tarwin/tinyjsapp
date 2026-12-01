# pageOrigin "app" (#123)

`cd test/page-origin/app && tinyjs dev`. Results print as
`page-origin: PASS|FAIL|INFO …` lines in the dev console; the page also
lists its own checks. The page reloads itself once (phase 2 checks a
`pushState` route survives a reload).

Covers: the main page at `app://localhost/`, `location.origin`,
`isSecureContext`, module imports, the `../shared/` fallback, JS/wasm MIME
types, byte ranges, 404 vs the SPA fallback, symlink and `%2e%2e` escapes,
`tiny.fileURL` (served under `/__tiny/file/`, never as a document), `<audio>`
and `new Audio()` from app:// with a Web Audio level check (on Linux through
the loopback media server), a
`win.open` page at `app://localhost/sub/page.html`, and two hostile
contexts served from a loopback server (an iframe inside the app's page,
and a window whose main frame is that server) trying to read the app's
files (and, on Linux, that neither is told the media server's secret).

Known and accepted: the remote iframe INSIDE the app's own page can load
app:// files as no-cors subresources (an `<img>`, a `<script>`); it can't
read them. The app's frontend is in the bundle anyway; the readAccess files
under `/__tiny/file/` are the ones that matter, and those are reported as
INFO lines.

Start over: delete the app's data dir (`app.tinyjs.test.pageorigin`).
