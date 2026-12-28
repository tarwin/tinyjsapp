# `tinyjs test` and `tinyjs mcp`

- `app/` is an app with its own tests. They cover every call a test can make:
  `cd test/control/app && tinyjs test`. Opens windows, about 25 seconds.
- `mcp.js` uses the MCP server from the outside, in the 2026-07-28 protocol and
  an older one: `bin/tjs run test/control/mcp.js`. Opens a window.
- `built.js` builds the app and fails if any of `runtime/testing.js` is in it.
  Headless, runs in CI.

On Linux without a screen, put `xvfb-run -a` in front.
