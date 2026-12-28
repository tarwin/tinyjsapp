# Hotkey releases, launch options, page errors, stopping a fetch

`check.js` is headless: the real bridge with a simulated launcher.

The rest needs a launcher. `cd test/app-events/app`, then `tinyjs dev` (or
`tinyjs build` and start `dist/`, which launch options need). The page tests
aborts and throws a few errors by itself. Everything is logged to
`<temp>/tinyjs-appevents.log`, one JSON line each:

- `page-abort` `AbortError` at about 200 ms, `page-stream` `enough` at about
  300 ms, and a `server … closed` line for each: the connection really ended.
- `error` lines for a thrown error, a rejection, a plain string, and **one**
  for a loop that throws 40 times.
- Hold Ctrl+Alt+Shift+F9: one `down`, and one `up` when F9 goes up.
- Create `<log>.unregister` while holding it: `unregistered`, then `up`.
- Start the built app again with options: a `second` line with `args` and `cwd`,
  on Windows and Linux.
- Create `<log>.quit` to close it.

Without a keyboard, send the keys with `CGEventPost` (macOS), `keybd_event`
(Windows) or XTest (Linux under X11 or Xvfb). For Wayland without a desktop that
has the GlobalShortcuts portal, run `gnome-shell --headless` in a
`dbus-run-session` with a small script that owns `org.freedesktop.portal.Desktop`
and emits `Activated`/`Deactivated` as `(osta{sv})`.
