# Quick Look size cap (#127)

A by-hand check for `tiny.macos.quickLook(paths, { maxWidth, maxHeight })`
— the parts a script can't drive. The automatic size checks are recorded in
TODO-verify.md's #127 section.

```sh
cd test/quicklook-cap/app && tinyjs dev
```

1. Click **500×400**. The panel should open no bigger than 500×400 points.
2. Press → and ← to move through the files (wide wallpapers, a square
   icon, a text file). Each one should stay inside the cap and keep its own
   shape. Uncapped, the wallpapers open much bigger.
3. Click the panel's full-screen button. It should fill the screen (full
   screen is never capped). Leave full screen: it should come back inside
   the cap.
4. Try **width 300** and **height 250** (one side only) and **none**.
5. **Choose files…** to try your own (PDFs, long documents, videos).

Tick the matching boxes in TODO-verify.md once seen.
