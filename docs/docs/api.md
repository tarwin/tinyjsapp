---
title: "calling the backend"
---

# calling the backend

<p class="tagline">tiny.api — request/response and events</p>

The page has no file system, processes or database; the [backend](./backend) has all of them. `tiny.api` is how the two talk: the page calls functions the backend exports in `api`, and the backend sends events back. This page also covers the small calls that sit beside it on `tiny`: logging, notifications, app info, quitting, and file URLs.

```js
// backend: src/backend/main.js
export const api = {
  greet: ({ name }) => `hello, ${name}`,
};

// page
const text = await tiny.api.call('greet', { name: 'Ada' });   // 'hello, Ada'
```

`tiny.api` itself is page-only: the backend calls its own functions directly, and talks back with `app.push` (see [events to the page](./backend#push)). For the rest, the backend twin has the same name on `app` — `tiny.notify()` is `app.notify()`, `tiny.app.info()` is `app.info()`, `tiny.quit()` is `app.quit()`. The [API map](./api-map) lists both sides.

## calling a function {#call}

`tiny.api.call(method, params?)` runs `api[method]` in the backend and resolves with what it returns.

```js
const notes = await tiny.api.call('listNotes', { folder: 'inbox' });
```

- **`params`** is any JSON value; the backend function gets `{}` when you pass nothing. It goes through `JSON.stringify`, so a `Date` arrives as a string and `undefined` fields are dropped.
- **The result** must be JSON too. A function that returns nothing (or `undefined`) resolves `null`.
- **Calls run concurrently.** The backend starts each call as it arrives and doesn't wait for one to finish before the next, so two calls that touch the same state can interleave at their `await`s.
- **Names**: tinyjs's own calls (`fetch`, `log`, `notify`, `store.get`, `win.close`, and every other name the `tiny` object sends) win over a backend function with the same name. Pick names that don't collide. See [api functions](./backend#api) for the backend side, including the caller's window id and origin.

## errors {#errors}

A backend function that throws rejects the page's promise. The rejection is the error's **message as a plain string**, not an `Error`:

```js
// backend
export const api = {
  openNote: async ({ path }) => {
    if (!path.endsWith('.md')) throw new Error('not a note');
    return new TextDecoder().decode(await tjs.readFile(path));
  },
};

// page
try {
  await tiny.api.call('openNote', { path });
} catch (msg) {
  showError(msg);        // 'not a note' — msg.message is undefined
}
```

The same holds for every `tiny` call that rejects. Other reasons a call rejects:

| rejection | why |
|---|---|
| `unknown method: <name>` | no `api` function, and no built-in call, has that name |
| `"<name>" is disabled by tinyjs.json "api"` | the [`api`](./config#api) gate in tinyjs.json doesn't allow that call for this page's origin |

Built-in calls win over your own: an `api` function named like one of them (`log`, `ping`, `quit`, `fetch`, `dialog.openFile`, `win.setTitle` …) is never called, because the page's call reaches the built-in. `tinyjs dev` prints a warning for each one at startup. Rename yours.

For errors the page should handle in code, return `{ ok: false, reason }` instead of throwing — the stack and any custom fields on a thrown error stay in the backend.

## types {#types}

In TypeScript, `call` takes any name and returns `any` until you describe your api. Do it once, in a file both sides can see, such as `src/api.d.ts`:

```ts
export interface Api {
  add(p: { a: number; b: number }): number;
  notes(): { id: string; title: string }[];
}
declare global {
  interface TinyApiRegistry extends Api {}
  interface TinyEventRegistry { tick: { now: number } }
}
```

Then `await tiny.api.call('add', { a: 1, b: 2 })` is a `number`, and a wrong name or parameter is an error in the editor. In the backend, `satisfies` checks that every function is there, and types its parameters:

```ts
import type { Api } from '../src/api';

export const api = {
  add: ({ a, b }) => a + b,
  notes: async (_p, app) => db.all(),
} satisfies TinyApiFor<Api>;
```

Events in `TinyEventRegistry` are typed in `tiny.api.on` and `app.push`; others stay untyped. In the Vite templates, add `"../src/api.d.ts"` to `include` in `backend/tsconfig.json`.

Projects made with an older tinyjs need [`tinyjs update-project`](./cli#update-project) first. Types are only a check while you write: a [wrapped site](./site-wrappers) can still send anything.

## events from the backend {#events}

The backend sends events with `app.push(name, data)` (every window), `app.win.push(name, data)` (the main window) or `app.window(id).push(name, data)` (one window). The page listens with `tiny.api.on`:

```js
// backend
setInterval(() => app.push('tick', { now: Date.now() }), 1000);

// page
const stop = tiny.api.on('tick', ({ now }) => { clock.textContent = new Date(now).toLocaleTimeString(); });
// later
stop();
```

- `tiny.api.on(event, fn)` adds a handler and returns a function that removes it. It's additive, like `addEventListener`: every handler for the event runs, in the order they were added.
- `tiny.api.off(event, fn)` removes a handler by reference.
- The `tiny.*.on` helpers (`tiny.menu.on`, `tiny.tray.on`, `tiny.theme.on`, `tiny.app.onNotificationClick`, …) wrap your function before subscribing, so `off(event, fn)` can't find it. Keep the function they return — it's the only way to unsubscribe.
- An event pushed before the page has subscribed is lost. A page that needs data at start should ask for it with `tiny.api.call` rather than wait for a push from [`init`](./backend#init).
- A handler that throws is reported in the console like any uncaught error, and the other handlers still run.

tinyjs sends its own events through the same channel, so you can listen to them by name too, and should avoid these names for your own: `menu`, `contextmenu`, `tray`, `trayclick`, `hotkey`, `hotkey-release`, `theme`, `sleep`, `wake`, `locale`, `open-url`, `open-files`, `second-launch`, `drop`, `notification-click`, `notification-action`, `media-key`, `window-state`, `window-closed`, `screens-changed`, `clipboard-change`, `audio-tap`, `update-available`, `navigate`, `download`, `popup`. The [backend hooks](./backend#hooks) table says what each one is.

## logging to the terminal {#log}

`tiny.log(msg)` prints in the terminal running the backend, tagged `[web]`, so the page's output and the backend's interleave in one place instead of one of them hiding in the webview inspector.

```js
tiny.log('loaded');
tiny.log({ notes: notes.length, ms: performance.now() });   // objects print as objects
await tiny.log('saved');   // resolves once the backend has printed it
```

`msg` can be anything JSON can carry.

Desktop notifications, `tiny.notify()`, have their own page: [notifications](./notifications).

## app info {#info}

`tiny.app.info()` resolves to what the app is and what it runs on:

```js
const { version, tinyjs, runtime } = await tiny.app.info();
// { version: '1.2.0', tinyjs: '0.62.1', runtime: 'txiki.js 26.11.0' }
```

| field | |
|---|---|
| `version` | your app's [`version`](./config#version) from tinyjs.json, or `'0.0.0'` without one |
| `tinyjs` | the tinyjs version that built the app; `'dev'` when tinyjs runs from a source checkout |
| `runtime` | the backend runtime, e.g. `'txiki.js 26.11.0'` |

In the backend it's `await app.info()`. Reading `app.info.version` without calling it still works but is deprecated.

## quitting {#quit}

`tiny.quit()` quits the app: every window closes and the backend exits. Window positions saved by [`rememberWindows`](./config#rememberWindows) are written first. In the backend it's `app.quit()`. Closing the main window from its page with `tiny.win.close()` also quits.

### cleaning up {#onQuit}

The backend outlives the window. Export `onQuit(app)` and it runs on every way the app ends: a quit from the menu, Dock or tray, closing the main window, `app.quit()`, logout, or the window process crashing. It may be async; the backend waits for it, up to 5 seconds, before it exits. This is where a helper process the backend started gets stopped:

```js
// backend
let server;
export function init(app) {
  server = app.spawnHidden(['./server', '--port', '8123']);
}
export async function onQuit(app) {
  await fetch('http://127.0.0.1:8123/shutdown', { method: 'POST' }).catch(() => {});
  server.kill();
}
```

The window is already gone when `onQuit` runs, so it can't show anything or ask the page. If the backend itself is killed, `onQuit` can't run; a helper that must never outlive the app should also exit when its stdin closes. On Windows a process started with `tjs.spawn` or `app.spawnHidden` is ended with the backend anyway.

### asking first {#onBeforeQuit}

To check before the app quits, for unsaved work say, export `onBeforeQuit(info, app)` in the backend, or register `tiny.app.onBeforeQuit(fn)` in a page. Return `false`, or a promise of `false`, to cancel. The backend is asked first, then each page that registered, the main window first and one at a time, so two dialogs never stack. The first `false` wins.

```js
// page
tiny.app.onBeforeQuit(async ({ reason }) => {
  if (!dirty) return true;
  return tiny.dialog.confirm('Quit without saving?');
});
```

`reason` says what the user did:

| reason | what the user did | macOS | Windows | Linux |
|---|---|---|---|---|
| `'window'` | closed the main window: close button, Alt+F4, taskbar "Close window" | ✓ | ✓ | ✓ |
| `'quit'` | ⌘Q, the app menu's Quit, Dock Quit, an AppleScript `quit` | ✓ | — | — |
| `'session'` | logged out, restarted or shut down | ✓ | — | — |

Windows and Linux have no app-wide Quit of their own; a Quit item in your own menu or tray calls `tiny.quit()`. At logout they end the app without asking, and whether `onQuit` gets to run depends on how the system stops the backend. On macOS a logout waits while you answer, and `onQuit` runs after.

Only quits the user asks for are checked. `tiny.quit()` and `app.quit()` quit at once, since the app already decided. Pass `{ ask: true }` to go through the same checks: `tiny.quit({ ask: true })` asks with reason `'quit'` and resolves `false` if something cancelled. Use it for a Quit item in your own tray or menu, so the check lives in one place:

```js
export function onTray(id, app) {
  if (id === 'quit') app.quit({ ask: true });
}
```

 A window set to [hide on close](./window#visibility) just hides, so nothing is asked. A page that isn't there can't trap the user: one that hasn't acknowledged the question within 2 seconds (it was reloading, say) counts as yes, and so does a handler that throws. Once a page has acknowledged, it's waited for, since its handler may be showing a dialog.

With an [`api`](./config#api) block, a page needs `app.beforeQuit` and `app.beforeQuitAnswer` to register, so a [wrapped site](./site-wrappers) can't stop the app from quitting unless you allow it.

## local files in the page {#fileURL}

`tiny.fileURL(path)` turns a path on disk into a `file://` URL for an `<img>`, `<audio>` or `<video>` `src`, escaped correctly on every OS. It runs in the page and returns a string at once.

```js
const path = await tiny.api.call('coverArt', { track });   // '/Users/me/Music/cover.jpg'
img.src = tiny.fileURL(path);
// Windows: tiny.fileURL('C:\\Music\\cover.jpg') → 'file:///C:/Music/cover.jpg'
// a UNC share: '\\\\nas\\music\\a.mp3' → 'file://nas/music/a.mp3'
```

Building the URL by hand with `'file://' + path` breaks on Windows: the drive letter becomes the URL's host.

On macOS the page may only load files inside its own folder. For anything outside it — and a path from the backend usually is — set [`readAccess`](./config#readAccess) in tinyjs.json. Without it the element fires `error` and nothing says why. Windows and Linux don't need it.

macOS also won't let a `file://` page load files from a different disk, even with `"readAccess": "/"`: a second partition, a USB drive or a network share under `/Volumes`, or the startup disk for an app run from a mounted `.dmg`. For a path on a different disk than the page, `tiny.fileURL` returns a `tiny-media://file/…` URL, and the app serves the file itself (seeking works). It's still limited to the `readAccess` folder, and only the app's own pages can use it. Web Audio (`createMediaElementSource`) works on it the same as on a `file://` track.

With [`"pageOrigin": "app"`](./config#pageOrigin), the page can't load `file://` URLs at all, so `tiny.fileURL` returns `app://localhost/__tiny/file/<path>` on every OS and the app serves the file (seeking works). The same rules apply: on macOS the file must be in the page's folder or the `readAccess` folder, on any disk; Windows and Linux serve any local file. Those URLs can't be opened as a page. On Linux, `<audio>` and `<video>` can't load an `app://` URL, so tinyjs plays them from a private `127.0.0.1` address that only the app's own pages know. That covers `fileURL` URLs and the app's own files; `src` still reads back the URL you set.
