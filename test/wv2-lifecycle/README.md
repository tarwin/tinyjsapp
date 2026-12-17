# WebView2 lifecycle rig (#129) — Windows

Drives the #129 checks in TODO-verify.md without clicking: quit paths, the
quit wait, `crash` events, visibility while minimized/hidden, renderer CPU,
audio. Run from PowerShell 7 with this checkout's launcher built
(`setup.ps1`). Set `$env:RIG_SCRATCH` to a folder for the logs.

- `start.ps1 <name> [-Agent]` — `tinyjs dev` in `app/` (or `agent/`, the same
  sources with `"mainWindow": false`, a tray and window `two`), CDP on port
  9333, stdout to `<name>.out`. The backend prints `RIG <ms> …` lines:
  `VIS`, `NAV` (incl. `crash`), `WSTATE`, `CLOSED`, `TRAY`, `ONQUIT`. On a
  main `crash` it reloads, as docs/docs/backend.md#crash says to.
- `cdp.mjs 9333 <title-part> "<js>"` — evaluate in a page (`main`, `two`);
  the backend is reachable as `tiny.api.call('openTwo' | 'hide' | 'show' |
  'doQuit' | 'tray' | 'presence' | 'hideOnClose', …)`.
- `win.ps1 list <pid>` / `minimize|restore|close <hwnd>` (WM_SYSCOMMAND, what
  the caption buttons send) / `wv2 <app-id>` (its msedgewebview2 processes by
  `--type`) / `cpu <pid> [sec]`.
- `quitwatch.ps1 <app-id> [-Close <hwnd>] [-Action '<ps>']` — ms until the
  window hides, the launcher exits, the last WebView2 process exits. With the
  quit wait working, WebView2 goes first (or in the same 50 ms poll).
- `tray.ps1 <launcher-pid> <index>` — picks a tray menu item by posting to the
  launcher's own menu window (never SendInput).
- `relaunch.ps1 [-Times 5]` — close and restart straight away, N times.
- `peak.ps1 [sec]` — Windows' session peak meter for WebView2's audio: what
  really reaches the mixer.
- `shot.ps1 <hwnd> <png>` — screen-grab a window, report % near-black.

Pitfalls: `Get-Process`'s `MainWindowHandle` may be a named window, not main —
take main's hwnd from `win.ps1 list` (class `webview`). `tinyjs dev` restarts
the app when a backend file changes, so don't edit the rig mid-run.
