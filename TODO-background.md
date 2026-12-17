# Background windows: throttle, freeze, discard

Planned 2026-12-17. Goal: a window nobody can see should cost close to
nothing — CPU and memory — when the app says so. Tray apps with a hidden main
window are the main beneficiary: today a parked page can hold a few hundred
MB and keep its timers running for the life of the app.

Nothing here is built yet except step 0. Parked 2026-12-17 after the macOS
measurements below.

## What the engines already do

| | throttle on its own | freeze (stop scripts, trim memory) | drop the page |
|---|---|---|---|
| Windows (WebView2) | only once `IsVisible` is FALSE — WebView2 gets no message when the top-level window is minimized or hidden | `ICoreWebView2_3::TrySuspend()` / `Resume()`; `ICoreWebView2_19::put_MemoryUsageTargetLevel(LOW)` | navigate to `about:blank` |
| macOS (WKWebView) | yes: hidden / occluded / minimized views throttle timers and rAF; App Nap on top | no public API (research: what WebKit does to a long-hidden view's WebContent process; any SPI) | `about:blank`, or SPI `_killWebContentProcess` |
| Linux (WebKitGTK) | yes, for unmapped / hidden views | no API; SIGSTOP on the web process is too crude (audio, IPC hang detection) | `about:blank`, or `webkit_web_view_terminate_web_process()` |

Chromium's intensive throttling also applies once hidden: chained timers in a
page hidden for 5+ minutes wake at most once a minute. A page that keeps time
with `setInterval` in a minimized window drifts. That is already true on
macOS/Linux via WebKit and becomes true on Windows with step 0.

## Step 0 — Windows reports hidden/minimized to WebView2 (done, `fix/win-webview2-shutdown`)

`wv_sync_visible()` in launcher-win.cc: `put_IsVisible(FALSE)` on minimize and
hide, TRUE on restore and show, for main and named windows (Microsoft's
documented guidance). Pages now see `document.visibilityState === 'hidden'`
when minimized, as they do on macOS and Linux. Checks in TODO-verify.md (#129
section).

## Step 1 — the API

Per window, opt-in; default stays "throttle" (what the engine does anyway).

```js
tiny.win.setWhenHidden('freeze');         // or app.window(id).setWhenHidden(…)
// 'throttle' (default) | 'freeze' | 'discard'
```

and the same as a window option: `"whenHidden"` in tinyjs.json for main,
`win.open(id, { whenHidden })` for others. Schema entry in
docs/public/schema/tinyjs.schema.json.

- **When it applies.** Window hidden (hideOnClose, tray apps, `win.hide()`)
  or minimized. Open question: minimized too, or hidden only? A minimized
  window is one click away, and resume latency matters there more. Leaning:
  hidden only by default, `{ minimized: true }` to include it.
- **Delay.** Not instantly — a window hidden for a moment (alt-tab, a quick
  hide/show) shouldn't pay a freeze/reload. Something like 30s, configurable.
- **`freeze`**: Windows: `TrySuspend` (+ memory target LOW); `Resume` on show.
  macOS/Linux: same as `throttle` (the engines don't offer more), and
  `tiny.capabilities` says so.
- **`discard`**: all three: remember the URL, load `about:blank`; on show,
  load the URL again. The page restarts from scratch. If the kill-the-process
  variants are used instead, they must NOT surface as `crash` (#129's
  filter: on Linux `web-process-terminated` with
  `WEBKIT_WEB_PROCESS_TERMINATED_BY_API`).
- **Telling the page.** A `'freeze'`/`'discard'` page event (or
  `tiny.win.onState`) fired *before* it happens, so the page can save state
  to `tiny.store`. Note the Page Lifecycle API's `freeze` / `resume` events
  may fire on their own under WebView2's `TrySuspend` — check, and either
  document them or use our own event everywhere for one story.
- **What stops.** A frozen or discarded page gets no `push` events, no
  timers, no audio. Work that must continue belongs in the backend (which
  isn't a webview). Pushes to a frozen window: queue, drop, or resume it?
  Leaning: drop, and say so; the page re-fetches on resume.
- **Audio.** A window playing audio should probably refuse to freeze/discard
  (TrySuspend may itself fail while media plays — confirm).

## Step 2 — docs

New section in docs/docs/window.md (or a page "background windows"), linked
from gotchas.md's "Hidden windows are slowed down" and from tray.md. Numbers:
measure a typical page (one of tinyjsapp-examples) hidden, frozen and
discarded on each OS and put them in the doc.

## Measured: macOS 27.2.1 (2026-12-17)

`test/wv2-lifecycle/app` copied, `index.html` given ~80 MB of touched
Float64Arrays + 5000 DOM nodes + a 1 Hz `setInterval` on top of its busy rAF;
the backend stepped through timed phases (`app.win.minimize/restore/hide/show`,
then `app.eval("location.href='about:blank'")`). Sampled the app's own WebKit
processes (the pids that appeared at launch) every 5 s: `ps` cpu time + rss,
`footprint -p` (Activity Monitor's number).

| phase | WebContent cpu | GPU cpu | WebContent footprint |
|---|---|---|---|
| visible | 20% | 9% | 120 MB |
| minimized, 120 s | 0.1% | 0.1% | 117 MB |
| hidden, 150 s | 0.5% | 0.3% | 120 MB |
| `about:blank`, 60 s | 0% | 0% | 107 MB |

- **CPU already goes to ~0** when hidden or minimized (rAF stops). The 1 Hz
  timer kept firing at 1 Hz while hidden, though: pages doing periodic work
  keep doing it. Windows matches since #129's `IsVisible` fix (renderer
  2.20 → 0.00 CPU-s per 5 s, TODO-verify.md).
- **Hiding frees no memory.** Neither does minimizing.
- **Navigating to `about:blank` freed 13 MB of 120.** Same WebContent pid;
  almost certainly WebKit's back/forward cache keeping the old page alive.
  So "discard by navigating away" barely works on macOS.
- `app.reload()` after that reloaded `about:blank` (it reloads the current
  URL): a discard must keep the page's URL itself.

### What that means

1. **`freeze` buys little.** The engines already take CPU to ~0; the only
   extra would be stopping timers outright, which only WebView2's
   `TrySuspend` does. Low priority.
2. **`discard` is the feature, and it has to end the page's process**, not
   navigate:
   - macOS: end the WebContent process (WebKit SPI, e.g.
     `_killWebContentProcess`; the launcher already uses SPI for "portable"),
     then reload the remembered URL on show. Reload after the process dies is
     verified (#129, TODO-verify.md).
   - Linux: `webkit_web_view_terminate_web_process()` (public); its
     `WEBKIT_WEB_PROCESS_TERMINATED_BY_API` reason keeps it out of `crash`.
   - Windows: unknown. WebView2 may share one renderer between windows of the
     same site in a profile, so one window's renderer may not be killable;
     `TrySuspend` + `MemoryUsageTargetLevel` LOW may be the most there is.
   - Either way the launcher must not report its own termination as `crash`.

### Next, when this is picked up

- macOS prototype of `discard` (end process, reload on show), measured with
  the same phases: expect ~120 MB → ~0 while hidden.
- Windows: the same phases plus `TrySuspend` and memory target LOW; check
  whether a hidden named window's renderer is shared with main's.
- Then settle the API and the open questions above.

Parked 2026-12-17: nothing shipped beyond step 0.

## Measurements still to take

- Windows: working set of the app's `msedgewebview2.exe` renderer + browser,
  for a visible / minimized (before and after step 0) / hidden / TrySuspend'd
  / about:blank page. Process Explorer or `Get-Process` sums.
- Linux: `WebKitWebProcess` RSS, same.

macOS answered this (above): `discard` is the real feature. If Linux matches, `freeze` is a
Windows-only nicety.
