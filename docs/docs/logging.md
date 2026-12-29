---
title: "logging"
---

# logging

<p class="tagline">keep what a built app prints in a file</p>

In `tinyjs dev`, everything your [backend](./backend) prints shows up in the terminal. A built app opened from Finder, Explorer or an app menu has no terminal, so that output is lost, and so is the error when it crashes on someone else's computer. Turn on a log file in tinyjs.json:

```json
{ "logFile": true }
```

Built apps then write to `app.log` in their logs folder. A string names the file instead: `"logFile": "myapp.log"`. `tinyjs dev` ignores the option and keeps printing to the terminal.

| | |
|---|---|
| **macOS** | `~/Library/Logs/<id>/app.log` |
| **Windows** | `%LOCALAPPDATA%\<id>\Logs\app.log` |
| **Linux** | `~/.local/state/<id>/app.log` |

That's `logs` from [`app.paths()`](./shell#paths), so a [portable app](./portable-apps) keeps its log in its own folder. To let people find it:

```js
await tiny.app.shell.reveal((await tiny.app.paths()).logs + '/app.log');
```

## what goes in it {#what}

| | macOS | Linux | Windows |
|---|---|---|---|
| `console.*` in the backend, `tiny.log` in a page | yes | yes | yes |
| uncaught errors and unhandled rejections, in the backend and in your pages | yes | yes | yes |
| errors while your backend's modules load | yes | yes | yes |
| messages from the launcher and the webview | yes | yes | launcher only |
| programs you start with inherited output | yes | yes | no |
| a crash inside the runtime itself | yes | yes | no |

Each start adds a line with the time, app version and process id. Lines aren't timestamped otherwise. The output goes to the file *instead of* the terminal, even when you start the built app from one; use `tail -f` to follow it.

A page error's line starts with `tinyjs: page error` and the window's id. To do more with errors than log them, such as sending them to a server, export [`onError`](./backend#errors). It also gets the end of this log when the app [didn't close properly](./backend#last-run) last time.

## size and privacy {#size}

When the file passes 5 MB it's copied to `app.1.log`, replacing the last copy, and starts again empty. That's checked at startup and once a minute.

On macOS and Linux only the user's own account can read the file. It's still plain text that people attach to bug reports, so don't print passwords or tokens.
