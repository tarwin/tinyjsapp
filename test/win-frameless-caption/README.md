# Frameless windows keep their caption style (#130)

`cd test/win-frameless-caption/app && tinyjs dev`. Results print as
`frameless-caption: PASS|FAIL|INFO …` lines in the dev console.

Windows only in what it guards, though it runs anywhere. A frameless window
used to drop `WS_CAPTION`; without it DWM skips the minimize / maximize /
restore animations, and clicking the taskbar button of the window in front
doesn't minimize it. Now the style stays and `WM_NCCALCSIZE` hides the title
bar. The checks make sure that costs nothing in size: main and a frameless
`kid` keep their page size through maximize, minimize/restore and
`setChrome({ frame })` both ways, and a maximized frameless kid fills the work
area exactly (with the caption style its frame overhangs the screen).

By eye (no API reaches the taskbar):

- click the taskbar button of the window in front — it minimizes, animated;
  click again — it restores, animated;
- maximize / restore a window (double-click is the page's, so use
  Win+Up / Win+Down) — animated;
- no title bar strip flashes at the top of either window when it is
  activated or deactivated.
