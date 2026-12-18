# Frameless windows still look right with `WS_CAPTION` (#130)

Companion to `../win-frameless-caption/` (which checks sizes). This one
checks what the screen shows, because a window that keeps its caption style
can draw a title bar strip or a border without any size changing. Windows
only.

    cd test/win-frameless-looks/app
    FL_RIG="$(cd .. && pwd -W)" tinyjs dev       # Git Bash; any abs path works

Leave the mouse and keyboard alone for ~30 s: the rig moves focus between
its own windows, and an app that isn't in front can't take focus (the log's
`focused after each show: 11111111` line says whether it could; all zeros
means the strip checks saw no focus changes and prove nothing). Results print
as `frameless-looks: PASS|FAIL|INFO …`; screenshots and JSON go to `out/`
(or `$FL_OUT`). Ctrl+C to quit when it prints `done`.

Windows: frameless main (`fl-main`, green) and three `win.open` kids —
`fl-square` (`squareCorners`), `fl-trans` (`frame: false, transparent: true`,
a red disc on nothing) and `fl-close` (`windowControls: ['close']`).

- `*-focused.png` / `*-unfocused.png`: each window with a 24px margin. Look:
  no title bar strip, no border on the kids, the desktop right up to the top
  edge of `fl-trans`.
- each window has `WS_CAPTION`; only `fl-close` lacks `WS_MINIMIZEBOX`.
  Without it the taskbar won't minimize the window. That's on purpose, and it
  can't be clicked from here: Windows 11 taskbar buttons offer no UIA
  Invoke, so a click would have to move the user's real mouse.
- strip: the top rows of two windows sampled ~60 fps for 5 s while focus
  ping-pongs between them (the `WM_NCACTIVATE` guard). `fl-trans` is info
  only — its top rows are whatever is behind it.
- fullscreen in and out of main: size AND pixels. `getState` reported
  500x400 while the page was a title bar short with a white band under it, so
  `strip-bottom` looks at the last rows.

`cap.ps1` does the capturing (screen pixels via CopyFromScreen, DPI-aware;
never PrintWindow), run through `launcher --run` so no console window steals
focus. Comparing against an older launcher: `TINYJS_LAUNCHER=<exe>` plus a
different `FL_OUT`, then diff the PNGs.
