---
title: "backend"
---

# backend

<p class="tagline">src/backend/main.js — full system access via <a href="https://txikijs.org/" target="_blank" rel="noopener">txiki.js</a></p>

Every tinyjs app is two processes: the page, in the system webview, and the backend, a JavaScript module running on [txiki.js](https://txikijs.org/). The backend has what the page doesn't — files, processes, sockets, a [sqlite](./sqlite) — through the `tjs` global and `tjs:*` modules. The page asks it for things with [`tiny.api.call`](./api), and it talks back with events. See [how it works](./how-it-works) for the wiring.

The backend is `src/backend/main.js` (or `.ts`), or wherever [`backend`](./config#backend) points. It exports up to three kinds of thing:

```js
// functions the page can call
export const api = {
  readNotes: async ({ dir }, app) => { /* … */ },
};

// runs once at startup
export async function init(app) {
  app.push('ready', { at: Date.now() });
}

// called when something happens: a menu item, a tray click, a file opened…
export function onMenu(id, app) {}
```

## api functions {#api}

Each function in `api` is a call the page can make:

```js
// backend
export const api = {
  rename: async ({ from, to }, app, { window, origin }) => {
    await tjs.rename(from, to);
    return { ok: true };
  },
};

// page
const r = await tiny.api.call('rename', { from: 'a.txt', to: 'b.txt' });
```

- **Arguments**: the params the page passed (`{}` if none), the [`app` handle](#app), and the caller — the id of the `window` it came from and the page's `origin`.
- **Returning** resolves the page's promise with the value, which must be JSON (`undefined` arrives as `null`). Functions may be `async`.
- **Throwing** rejects the page's promise with the error's message — a plain string, not an `Error`, so `catch (msg)` gets the text itself and `msg.message` is `undefined`. The stack and any custom fields stay behind; for anything richer, return `{ ok: false, … }` instead.
- **Names**: `fetch`, `log`, `notify`, `ping` and `quit` are tinyjs's own calls and win over yours, as do dotted names like `win.close`. Pick other names.

Expose named operations (`rename`, `saveNote`) rather than general ones (`exec(cmd)`, `query(sql)`): anything in `api` can be called by any page the app loads. An app that loads a site it doesn't control must limit calls with [`api` in tinyjs.json](./config#api).

## init {#init}

`init(app)` runs once, after the native window exists — the page may still be loading. Set things up here: menus, a tray icon, hotkeys, a database. A page that needs data on start should ask for it with an `api` call rather than wait for a push from `init`, which can arrive before the page has subscribed.

## events to the page {#push}

`app.push(name, data)` sends an event to every window; the page listens with `tiny.api.on(name, fn)`. `app.win.push(name, data)` reaches only the main window, and `app.window(id).push(…)` one window. With an [`api`](./config#api) block, a page from an origin the app didn't ship — a [wrapped site](./site-wrappers#events) — only gets events its rules allow; your own events need `event.<name>`.

```js
// backend
setInterval(() => app.push('tick', { now: Date.now() }), 1000);

// page
const off = tiny.api.on('tick', ({ now }) => { … });
```

## hooks {#hooks}

Export any of these and tinyjs calls it. Each also reaches the page as an event, mostly with its own `tiny` listener. A hook that throws is reported in the console, and to [`onError`](#errors), and the app carries on.

| export | called when | see |
|---|---|---|
| `onMenu(id, app)` | a menu bar item is chosen | [menus](./menus) |
| `onContextMenu(id, app)` | a custom right-click menu item is chosen | [menus](./menus) |
| `onTray(id, app)` | a tray menu item is chosen; `id` is `null` for a click on the icon itself | [tray](./tray) |
| `onHotkey(id, app)` | a global hotkey is pressed | [hotkeys](./hotkeys) |
| `onHotkeyRelease(id, app)` | …and let go | [hotkeys](./hotkeys#release) |
| `onSystem(kind, value, app)` | the theme changes, or the computer sleeps or wakes (`'theme'`, `'sleep'`, `'wake'`) | [system](./system) |
| `onLocale(info, app)` | the OS language, region or time zone changes (on Linux, only the time zone) | [system](./system#locale) |
| `onOpenUrl(url, app)` | a `myapp://` link opens the app | [deep links](./deep-links) |
| `onOpenFiles(paths, app)` | files or folders are opened with the app | [deep links](./deep-links) |
| `onSecondLaunch(info, app)` | the app is started again while it's open (Windows, Linux) — return `false` to stay in the background | [deep links](./deep-links#second-launch) |
| `onNotificationClick(id, app)` | a notification is clicked | [notifications](./notifications#clicks) |
| `onNotificationAction(info, app)` | a notification's button is pressed, or it's replied to | [notifications](./notifications#actions) |
| `onMediaKey(info, app)` | a media key (play/pause, next…) is pressed | [media](./media) |
| `onWindowState(info, app)` | a window goes full screen, is maximized or minimized, or gains or loses focus | [tiny.win](./window) |
| `onWindowClosed(id, app)` | a window closes | [multiple windows](./multiple-windows) |
| `onClipboardChange(info, app)` | the clipboard changes (exporting it starts watching) | [clipboard](./clipboard) |
| `onAudioTap(chunk, app)` | a chunk of tapped audio arrives | [audioTap](./audiotap) |
| `onUpdateAvailable(info, app)` | an automatic update check finds a newer version | [auto-update](./auto-update) |
| `onNavigate(info, app)` | a page navigates or [crashes](#crash) — and the backend may allow or block a navigation | [site wrappers](./site-wrappers) |
| `onDownload(info, app)` | a download starts, finishes or fails — it reports; the [`downloads`](./config#downloads) setting decides | [site wrappers](./site-wrappers) |
| `onWindowOpen(info, app)` | a page opens a popup — and the backend decides where it goes | [site wrappers](./site-wrappers) |
| `onBeforeQuit(info, app)` | the user asks to quit — return `false` to cancel | [quitting](./api#quit) |
| `onQuit(app)` | the app is ending, whatever the reason — awaited, up to 5 seconds | [quitting](./api#quit) |
| `onError(err, app)` | something failed and nobody caught it, in a page or the backend, or the app didn't close properly last time | [below](#errors) |

### errors nobody caught {#errors}

`onError` hears about uncaught errors, so you can log them or send them to a server of yours. tinyjs sends nothing anywhere by itself.

```js
export async function onError(err, app) {
  await fetch('https://example.com/errors', {
    method: 'POST',
    body: JSON.stringify({ ...err, version: (await app.info()).version }),
  });
}
```

`err` has `source`, `message`, `name`, `stack`, `window`, `url`, `line`, `column`, `time`, `fatal` and `lastRun`. `source` says where it came from:

- **`'page'`**: an uncaught error or unhandled rejection in one of your pages. A page reports at most 20 in 10 seconds, and not the same one twice in a row. A [wrapped site's](./site-wrappers) own errors aren't reported.
- **`'crash'`**: a page's process died. See [below](#crash).
- **`'backend'`**: a hook that threw, or, with `fatal: true`, an error nothing caught: a throw in a timer, or an unhandled rejection. That still ends the app, as it always has. With an `onError` it first waits for the promise you return, up to 2 seconds.
- **`'last-run'`**: the app didn't close properly last time. See [below](#last-run).

Page errors are also printed: in the terminal in `tinyjs dev`, and in the [log file](./logging) of a built app that has one.

Paths in `stack` and `url` often hold the user's name, and messages can hold what they typed. Tell people what you collect. An error while the backend's modules load, before the app has started, only reaches the log file.

### when the app didn't close properly {#last-run}

A process that crashes can't report it, so a built app with an `onError` hears about it at its next start, once `init(app)` has run:

```js
export function onError(err, app) {
  if (err.source !== 'last-run') return;
  console.log(err.message);          // "the app didn't close properly last time: …"
  console.log(err.lastRun.version);  // the version that was running
  console.log(err.lastRun.log);      // the end of its log
}
```

`err.lastRun` has the app's `version` at the time, when it `started` (ms since 1970), and the last 8,000 characters of its `log`. The log is empty unless you turn on [`logFile`](./logging).

Quitting, logging out and shutting down are all normal ends. So is an error your `onError` has already heard about with `fatal: true`. A force quit is reported, because it looks the same as a crash, so don't tell people the app crashed. The message says which part of the app went first, when that's known, and not why. A power cut isn't reported.

End the app with `app.quit()`. If the backend calls `tjs.exit()` itself, that counts as not closing properly.

`tinyjs dev` doesn't report any of this. tinyjs keeps a small file named `.running-<process id>.json` in the app's [data folder](./shell#paths) while the app runs. It holds the app's version and when it started, and nothing is sent anywhere.

### when a page crashes {#crash}

If the process drawing a window's page dies or is killed, `onNavigate` gets `{ window, kind: 'crash', url }`. The window stays open but shows a blank or error page, and nothing reloads it for you. On every platform it's up to the app to decide what happens next.

The page that crashed can't hear about it, because its `tiny.api.on('navigate', fn)` died with it. The backend hears it, and so do the app's other windows.

To bring the main window back, reload it. Count the reloads, so a page that crashes as it loads doesn't loop forever:

```js
let reloads = 0;
export function onNavigate(info, app) {
  if (info.kind === 'finish') reloads = 0;
  if (info.kind === 'crash' && info.window === 'main' && reloads++ < 3) app.reload();
}
```

For another window, close it and open it again with `app.win.open(id, …)`.

- **What counts as a crash.** The page's own process exiting. On Windows, WebView2 also restarts its GPU and helper processes by itself, and an iframe's process dying leaves the page standing; neither is reported. A page that stops responding isn't reported either.
- **Windows.** If WebView2's browser process dies, every window gets `crash` at once and reloading can't bring them back. The app has to be started again.

## the app handle {#app}

The `app` passed to `init`, hooks and `api` functions has the same calls the page has on `tiny`, under the same names: a page's `tiny.win.setTitle()` is `app.win.setTitle()` for the main window, `tiny.store.get()` is `app.store.get()`, `tiny.app.paths()` is `app.paths()`, and so on. The [API map](./api-map) lists every call on both sides. Other windows are `app.window(id)`.

[`app.dialog`](./dialogs) has the same file pickers and message boxes as `tiny.dialog`. Use it from `init` or async hooks such as `onTray`; it also works with `"mainWindow": false`, without creating a WebView.

The backend has two calls of its own. [`app.upload(url, path, opts)`](./fetch#upload) sends a file from disk, with progress. `app.spawnHidden(args, opts)` is `tjs.spawn` that never flashes a console window on Windows. A console program spawned from a built Windows app otherwise opens a terminal window each time; on macOS and Linux it's the same as `tjs.spawn`.

## what the backend can use {#runtime}

- **txiki.js**: files, processes, sockets, an HTTP server, workers — the `tjs` global and `tjs:*` modules. See [txiki.js](./txiki) for what's there and links to its reference.
- **Web APIs**: `fetch`, `TextEncoder`, `crypto.subtle`, `URL`, `WebSocket` and the rest txiki.js provides — [listed here](./txiki#web).
- **npm packages**, in a TypeScript backend: it's bundled with esbuild, so anything that doesn't need Node's built-in modules works.
- **Your own files**: [resources](./resources) for data, [executables](./executables) for programs, [shared code](./shared-code) for modules the page uses too.
- **A database**: SQLite is built in — see [sqlite](./sqlite).
- **The webview's cookies**: read and change them with `app.cookies` — see [cookies](./cookies).

The page can't use any of this directly: it has no `tjs`, so expose what it needs through `api`.
