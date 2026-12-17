# Background windows: throttle, freeze, discard

Planned 2026-12-17. Goal: a window nobody can see should cost close to
nothing — CPU and memory — when the app says so. Tray apps with a hidden main
window are the main beneficiary: today a parked page can hold a few hundred
MB and keep its timers running for the life of the app.

Nothing here is built yet except step 0.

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

## Measurements to take first

- Windows: working set of the app's `msedgewebview2.exe` renderer + browser,
  for a visible / minimized (before and after step 0) / hidden / TrySuspend'd
  / about:blank page. Process Explorer or `Get-Process` sums.
- macOS: WebContent process RSS, visible vs hidden for 10 minutes.
- Linux: `WebKitWebProcess` RSS, same.

If macOS/Linux already get most of the way by themselves, `freeze` is a
Windows-only nicety and `discard` is the real feature.
