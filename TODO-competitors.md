# Competitors: what they have that we don't, with a plan for each

Researched and written 2026-12-27, against v0.84.1. Built so
far: 1a (the WebView2 message), 1b (the Windows setup), section 3 step 1
(`onError`), section 4 (typed `api.call`), section 5 step 1 (the CI docs page),
section 2 up to step 5 (snapshot, `tinyjs mcp`, `tinyjs test`),
and the three gaps under [smaller APIs](#gaps-in-calls-we-already-have).
Facts about other projects come from their docs and repos in the last week of
December 2026, so check them again before quoting them anywhere public.

The API holds up well. What we're missing is mostly around it: getting an app
onto someone's computer, testing it, and hearing about it when it breaks.

Sizes used below:

- **S**: JavaScript only, or one small op in each launcher.
- **M**: real native work on all three OSes, or a new packaging format.
- **L**: changes how the pieces fit together.

## The order I'd do them in

| # | what | size | why here |
|---|---|---|---|
| 1 | [Installers](#1-installers) | M | Windows is done, `.deb` is next |
| 2 | [Testing and agent control](#2-testing-and-agent-control) | M | done, apart from real mouse and key input |
| 3 | [Error reports](#3-error-reports) | S, then M | `onError` is done, crashes from last time are next |
| 4 | [Typed `api.call`](#4-typed-apicall) | S | done |
| 5 | [OAuth sign-in helper](#oauth-sign-in) | S | no launcher work |
| 6 | [Building for other OSes](#5-building-for-other-oses) | M | the docs page and CI file are written, `--target` is next |
| 7 | [Windows and Linux parity](#windows-and-linux-parity) | S to M each | locale first |
| 8 | [Terminals](#6-terminals-pty) | M | opens up a kind of app we can't do now |
| 9 | [Small window and system calls](#smaller-apis) | S each | fill in as people ask |
| 10 | [Plugins](#7-plugins) | S | a documented convention, no registry |

Phones and Tiny Serve have [their own section](#phones-and-tiny-serve). They're
a direction to choose, so they don't have a place in the queue.

## Who's out there

| project | stars | version | what it has that we should look at |
|---|---|---|---|
| Electron | 124,687 | 45.8.2 | the widest API: crash reporter, jump lists, content protection, power events |
| Tauri | 114,299 | 2.13.1, 3.0 alpha | about 30 official plugins, packaging for everything, phones, WebDriver |
| Deno desktop | 109,109, all of Deno | 2.9+, experimental | all targets from one machine, error reporting, update rollback |
| Wails | 37,452 | 3.2.0 | generated bindings, an MCP server inside the app, a server build, phones |
| Electrobun | 13,173 | 2.0.8 | installers on every target, small update patches, a webview tag |
| Neutralino | 8,728 | 6.11.0 | window snapshots, extensions in any language |
| One | 4,925 | 3.26.5 | React without a webview, on phones and desktop |

What developers actually install is a better guide than feature lists. Recent
crates.io downloads for third-party Tauri plugins, roughly:

| plugin | downloads | do we have it? |
|---|---|---|
| WebDriver, for wdio | 577k | no, see 2 |
| Sentry | 448k | no, see 3 |
| MCP bridge | 378k | no, see 2 |
| positioner | 231k | yes, `tray` position and `screens` |
| oauth | 172k | no |
| prevent-default | 156k | yes, `browserAccelerators` and `contextMenu` |
| macOS 60 fps unlock | 150k | no |
| macOS permissions | 109k | yes, `permissions` |
| liquid glass | 86k | no, vibrancy only |
| share | 54k | macOS only |
| PTY | 15k | no |

Three of the top four are testing or error reporting. On npm, `electron-builder`
gets 42.9M downloads a month against Electron's 62.9M, which says how much of
the job is packaging. `node-pty` gets 30.8M.

## Rules for anything added from this file

- Window-scoped ops go through `forWin(m)` and `CMD@<winid>`.
- Each call has a `capabilities()` entry on every OS, declared `false` until
  someone has watched it work there. That goes in TODO-verify.md.
- Update `tiny.d.ts`, the docs page, the schema for new config keys, and
  regenerate the API map.
- A new builtin is reachable from a wrapped site unless the `"api"` gate covers
  it. Check with a hostile page, as in TODO-site-wrapper.md.
- Prefer an op the page and the backend can both call.

---

# The big ones

## 1. Installers

**Today.** macOS has `--dmg` and `notarize`. Windows is a `dist\` folder the
developer zips. Linux is a folder or `.tar.gz`, and the user must install
WebKitGTK and AppIndicator by hand or the app won't start.

### 1a. Say something when WebView2 is missing. Shipped in 0.84.2

`launcher-win.cc` looks for the runtime before it opens a window. If it's
missing, a built app shows a box that offers Microsoft's download page, then
exits. `tinyjs dev` prints the same thing to the terminal. A tray-only app
(`"mainWindow": false`) says it when a window is opened, and keeps running.

A removed runtime can leave its registry entry behind. The old launcher then
waited forever with no window, so `loader.hh` now also checks that the DLL is
there.

What I tried, and what's still owed on a real PC without WebView2, is in
TODO-verify.md.

### 1b. Windows setup.exe. Shipped in 0.85.0

`tinyjs build --installer` writes `dist/<name>-<version>-setup.exe` with NSIS
3.13. The script comes from `runtime/win-installer.js`, `makeInstaller()` in
cli.js does the rest, and docs/docs/windows-setup.md describes it. What was
tried is in TODO-verify.md. `test/win-installer/run.ps1` repeats most of it.

Things that weren't obvious:

- **It installs per user, never into Program Files.** The updater swaps files in
  the app's own folder, which it can't do there.
- **NSIS's `RMDir /r` follows folder links** and deletes what's behind them. The
  script has its own `RemoveTree`.
- **A locked exe doesn't mean the app is open.** Windows holds a new exe for some
  seconds. `launcher.exe --running <folder>` answers the real question.
- **Entries are found by what their command points at**, not by name. Another
  app, or another copy of this one, may have taken them over since.
- **`DisplayVersion` goes stale after an update**, so the bridge refreshes it.

Left out on purpose:

- Building it on macOS or Linux. `makensis` runs there, but the exe itself has
  to come from Windows until `--target` exists, see section 5.
- A custom `script`, other languages, and one setup for both CPUs.
- Removing `secrets` from Credential Manager.

### 1c. Linux .deb. M

`tinyjs build --deb` writes `dist/<name>_<version>_<arch>.deb`.

We can write the file ourselves on any OS. A `.deb` is an `ar` archive with
60-byte headers holding `debian-binary`, `control.tar.gz` and `data.tar.gz`. A
small tar writer of our own is worth having: it sets root ownership and the
executable bit even when building on Windows, and section 5 needs it too.

Contents:

- `/usr/lib/<name>/`, the whole `dist/` folder, and a `/usr/bin/<name>` symlink.
- `/usr/share/applications/<id>.desktop`, the icon under `hicolor`, and the
  MIME file for custom extensions. The bridge generates these already, so move
  that code somewhere cli.js can import.
- `Depends: libwebkit2gtk-4.1-0, libgtk-3-0, libayatana-appindicator3-1`. Check
  the rest with `ldd launcher-linux`. Ubuntu 24.04 and Debian 13 renamed GTK to
  `libgtk-3-0t64`, which should satisfy the old name. Confirm on both.

Two things in the app have to change, or packaged installs will misbehave:

1. **Registration.** On every start, bridge.js writes
   `~/.local/share/applications/<id>.desktop`. That hides the packaged entry and
   stays behind after `apt remove`. A packaged app must skip it.
2. **Updates.** `/usr/lib` belongs to root. `installUpdate()` would download
   everything, then fail in `swapBundle` with "insufficient permissions?".

Fix both with one marker file beside the exe, `.tinyjs-package`, containing
`deb`. With it, registration is skipped, `update.check()` still works and
returns `managed: "deb"`, and `update.install()` rejects at once with
`code: "managed"` so the app can open its download page. The setup.exe doesn't
need a marker, since it updates itself.

Later, `update.install()` could download the new `.deb` and run
`pkexec apt install`. That needs `.deb` entries in the manifest and an agent on
the desktop to ask for the password.

### 1d. Other Linux formats

- **rpm.** After the .deb. The format is harder to write by hand, so use
  `rpmbuild`, which Ubuntu has as a package, and run it in CI. Dependencies are
  `webkit2gtk4.1` and `libayatana-appindicator-gtk3`. Same marker.
- **AUR.** A PKGBUILD in the docs that wraps the `.tar.gz`. No code.
- **Flatpak.** GNOME's runtime includes WebKitGTK, which solves the dependency
  problem and opens Flathub. The sandbox gets in the way of file registration,
  the PipeWire tools we spawn, and launch at login. Try it with one example app,
  then decide.
- **AppImage.** Only useful if it bundles WebKitGTK. Without that it's our
  `.tar.gz` with another name. Leave it until someone asks.

### 1e. Windows signing, without reopening #19

#19 is parked, and this doesn't change that. But **a developer with their own
certificate can't sign a tinyjs app today.** The app rides at the end of
`<name>.exe`, and txiki looks for its marker in the last four bytes of the file.
A signature is added after that.

Checked on macOS with the shipped runtime: a compiled app with 4 KB appended ran
as bare `tjs`, and `--version` printed `v26.11.0`. Checked on Windows 11 on
2026-12-27 with a throwaway self-signed certificate: the backend ran before
signing `<name>.exe` and didn't after. Whether a signed `launcher.exe` still
runs wasn't tried.

1. ~~Reproduce on Windows with a self-signed certificate.~~ Done.
2. Fix it upstream in txiki: when the exe has a PE security directory, treat its
   offset as the end of the file. Our build pads the file to 8 bytes first, so
   the signing tool adds nothing in between.
3. If upstream is slow, do what the macOS bundle does. Ship an unmodified
   runtime and keep the app as files beside it.
4. Then add `"signCommand"`, used inside `"windows"`, run on every exe we emit
   and on the setup and its uninstaller. It has to be the last step, after icons
   and the trailer:

```json
"windows": { "signCommand": "signtool sign /fd SHA256 /tr http://… /td SHA256 {file}" }
```

Until step 2 or 3 lands, the docs say not to sign `<name>.exe`
(`docs/docs/ci.md#windows`).

### 1f. Stores

- **winget.** Once there's a setup.exe, listing an app is a pull request with
  its URL and hash. Write a docs page, and maybe have `publish` print the
  manifest.
- **Microsoft Store.** Worth a trial because the Store signs MSIX packages
  itself, so there's no certificate to buy and no SmartScreen warning. The
  install folder is read-only there, so it needs the `managed` marker, and
  schemes and file types move into the package manifest. Try one example app.
- **Mac App Store.** Needs the sandbox, an `inherit` entitlement on `tjs`, and
  an audit of the launcher for private API. Not unless someone asks.
- **Homebrew.** Declined for tinyjs itself in #55. A docs paragraph on making a
  tap for your own app would be enough.

### 1g. Notarized update zips. S

`tinyjs publish` rebuilds and doesn't notarize, so the app inside the macOS
update zip has no ticket. Updates work anyway, since a file we download carries
no quarantine flag. It matters for people who host the zip as their download.
Add `publish --notarize`: build, notarize, staple, then zip.

## 2. Testing and agent control

**Who has it.** Wails can build an MCP server into an app: list windows, read
the DOM, run JS, click, type, call bound methods. One has `one mcp`, `one test`
and `one verify`. Tauri has WebDriver through a plugin that runs the server
inside the app, which is how it gets round macOS having no WebDriver for
WKWebView.

**What we had.** `TINYJS_HTML` self-driving pages, `TINYJS_TEST_AUTODLG` for
native dialogs, and `test/run-headless.sh`. These are for our tests.

**Steps 1 to 5 shipped in 0.85.0.** `runtime/testing.js`
is the control layer, `runtime/control-client.js` talks to it, and
`runtime/mcp.js` and `runtime/test-runner.js` sit on that. Docs:
`docs/docs/testing.md` and `docs/docs/agents.md`. What differs from the plan
below:

- Dialogs are answered in the bridge's connection, before they reach the
  launcher, so `AUTODLG` wasn't needed. In a test, one without an answer is
  cancelled.
- `test` is a global, with `launch` passed to each test, so a test file has no
  import that only `tinyjs test` could resolve.
- On macOS all dev apps share one WebKit storage. A test's launcher gets
  `TINYJS_PORTABLE_DIR` instead, which a bundled app ignores.
- `test/control/built.js` builds an app and fails if any of it is inside.

**Left for later:** real mouse and key input, so `:hover`, `isTrusted` and
things only a real click may do work. And moving our own GUI checks over to
`tinyjs test`.

### Step 1: a snapshot of a window. M, useful on its own

`app.window(id).snapshot({ path })`, or PNG bytes without a path. Electron has
`capturePage`, Neutralino has `window.snapshot`.

| OS | call |
|---|---|
| macOS | `-[WKWebView takeSnapshotWithConfiguration:completionHandler:]` |
| Windows | `ICoreWebView2::CapturePreview` to a PNG stream |
| Linux | `webkit_web_view_get_snapshot`, then a cairo PNG |

It captures the page, not the frame, and needs no screen recording permission.
It should also work on Wayland, where `captureScreen` can't. Check what each
engine returns for a hidden or minimized window.

### Step 2: eval that answers. S

`EVAL` is one-way. Wrap the code so its result comes back through a dev-only
backend method, keyed by an id, with a timeout. That handles promises the same
way on all three engines. The native completion handlers differ: WebView2's
`ExecuteScript` doesn't wait for a promise.

### Step 3: the control layer. S

`runtime/testing.js`, imported by the generated entry in dev only, the way
`log.js` is imported only when `logFile` is set. It provides:

- windows: list, snapshot, wait for one to open
- page: a text outline of the DOM with a ref per element, click, type, press,
  wait for text or a selector
- backend: call an `api` method, wait for an event, read the log
- native: answer the next dialog, using the `AUTODLG` code

Clicks and keys start as DOM events, so `isTrusted` is false and anything that
needs a real user gesture won't fire. WebView2 can send real input through
`CallDevToolsProtocolMethod`. macOS would need synthesized `NSEvent`s and Linux
XTest. Add those only where DOM events fall short.

It listens on a Unix socket or named pipe in the private temp folder the bridge
already makes. **No TCP port.** Wails uses 127.0.0.1:9099, and any program or
web page on the machine can try that.

### Step 4: `tinyjs mcp`. S

An MCP server over stdio that connects to the app `tinyjs dev` is running, or
starts it. Tools map one to one onto step 3. Add a line to the skill so agents
know it exists.

### Step 5: `tinyjs test`. M

```js
// test/notes.test.js
import { test, launch } from 'tinyjs:test';

test('adds a note', async (t) => {
  const app = await launch({ data: 'fresh' });   // empty store in a temp folder
  const win = await app.window('main');
  await win.type('#title', 'Milk');
  await win.click('#add');
  await win.waitForText('Milk');
  t.is((await app.call('notes')).length, 1);
});
```

A fresh data folder per run matters most, so tests never touch the developer's
real store. txiki has a test runner of its own. See whether we can use it before
writing one. On Linux CI it runs under `xvfb-run`, as our checks do.

### Step 6: WebDriver, only if asked

It lets people use wdio or Selenium suites they already have. Steps 1 to 5 cover
new apps.

**Safety.** This is remote control of the app, so a built app must not contain
it. Add a headless check that builds an app and fails if any of `testing.js` is
in `dist/`. An environment variable must not be able to turn it on, as with
`TINYJS_DEBUG` now.

## 3. Error reports

**Who has it.** Deno posts JSON to a URL you name: message, stack, version,
platform, for backend errors, page errors and panics. Electron has
`crashReporter`. Sentry is one of the most used plugins on Tauri and Electron.

**Today.** `logFile` catches backend output, uncaught errors and unhandled
rejections. Page errors stay in the page unless the app forwards them. Windows
doesn't log a runtime crash.

### Step 1: `onError(info, app)`. Shipped in 0.85.0

```js
export function onError(err, app) {
  // { source: 'page' | 'backend' | 'crash', window, message, stack, url, line, column, time }
}
```

- tiny.js listens for `error` and `unhandledrejection` and sends them to the
  backend. Skip repeats and cap the rate, or a loop that throws will flood it.
- On the backend, `log.js` shows the traps. txiki reports a throw in a timer
  straight to C stderr and exits with no `error` event, which is why `log.js`
  wraps `setTimeout` and friends. Move that wrapping somewhere both can use.
- `onNavigate` already reports a crashed page. Pass it on as `source: 'crash'`.
- Write page errors to `logFile` too, so the docs can drop "Errors in a page
  stay in the page".
- Wrapped sites: ignore errors from origins that aren't the app's own.

### Step 2: crashes from last time. S

A process that crashed can't report it. Write a small file at start and delete
it on a clean exit. If it's there at the next start, call `onError` with
`source: 'crash'` and the end of the log. A forced quit or a power cut looks
the same, so call it "didn't close properly".

### Step 3: sending them. S

```json
"errors": { "url": "https://example.com/errors", "ask": true }
```

Off unless set, and only to the developer's own URL. We host nothing. Save each
report to disk first and send it at the next start, because a dying process
can't finish a request. Replace the home folder in paths, since it often holds
the user's name. With `"ask": true` the user is asked before anything is sent.

Accepting a Sentry DSN here would save people a server. Sentry's envelope format
is plain HTTP, so it doesn't need their SDK.

### Step 4: native crashes. M

A minidump on Windows through `SetUnhandledExceptionFilter`, the matching `.ips`
from `~/Library/Logs/DiagnosticReports` on macOS, `coredumpctl` on Linux. Only
after 1 to 3, and only if reports show we need it.

**Readable stacks.** A TypeScript backend is bundled by esbuild with no source
map, so line numbers point into the bundle. txiki has a `sourcemap.js` in its
core. Find out what it does, then try `--sourcemap` in dev builds first.

## 4. Typed `api.call`. Shipped in 0.85.0

`call(method: string, params?: unknown): Promise<any>` today. Wails and
Electrobun both type this. It needs no runtime change at all.

The app describes its API once, in `types/api.d.ts`:

```ts
export interface Api {
  add(p: { a: number; b: number }): number;
  notes(): { id: string; title: string }[];
}
declare global { interface TinyApiRegistry extends Api {} }
```

The backend checks against it, and gets its parameters typed:

```ts
export const api = {
  add: ({ a, b }) => a + b,
  notes: async (_p, app) => [...],
} satisfies TinyApiFor<Api>;
```

The page needs no changes: `await tiny.api.call('add', { a: 1, b: 2 })` is a
`number`. In `tiny.d.ts`:

```ts
declare interface TinyApiRegistry {}
declare type TinyApiFor<T> = {
  [K in keyof T]: T[K] extends (...a: infer A) => infer R
    ? (params: A extends [] ? unknown : A[0], app: TinyApp, meta: TinyApiMeta) => R | Promise<Awaited<R>>
    : never;
};
declare interface TinyCall {
  <K extends keyof TinyApiRegistry>(
    method: K,
    ...params: TinyApiRegistry[K] extends (...a: infer A) => any ? A : never
  ): Promise<TinyApiRegistry[K] extends (...a: any[]) => infer R ? Awaited<R> : never>;
  (method: keyof TinyApiRegistry extends never ? string : never, params?: unknown): Promise<any>;
}
```

Compiled with TypeScript 6.0.2 in strict mode. Correct calls pass. Wrong
parameters, an unknown method, a missing handler and a wrong return type all
fail. A project that declares nothing compiles as it does now. One flaw: leaving
out a required parameter gives a confusing message about `never`.

Steps:

1. Add the types. Do the same for events, `TinyEventRegistry` for
   `api.on` and `app.push`.
2. Use them in the TypeScript templates, and show the JSDoc version for plain
   JavaScript.
3. Leave out runtime checks. The docs should say types don't validate what a
   wrapped site sends.

Why not derive the types from `backend/main.ts`? The page's compiler would then
load the backend and need `tjs` types, which the Vite templates leave out of
`src/` on purpose.

## 5. Building for other OSes

Deno builds every target from one machine. We build for the OS we're on, plus
the other CPU on macOS.

### Step 1: a CI file and a docs page. Done 2026-12-27

`docs/docs/ci.md` has a workflow for macOS, Windows and Linux on both CPUs,
with Mac signing, notarizing, signed updates and a draft release. It ran on
GitHub on all five runners. Signing with a real Apple certificate is still
untested; the list is in TODO-verify.md.

It uses Ubuntu 24.04, not 22.04. An app build copies our released binaries, so
the runner doesn't change the glibc floor: built on 24.04, `launcher` needs
GLIBC 2.34 and the app 2.35. The 22.04 rule is for compiling `tjs` and the
launcher, which only our own release does.

Next: ship the file with `tinyjs new`, or add a `tinyjs ci` command that writes
it.

### Step 2: `--target` for Windows and Linux. M

`tinyjs build --target windows-x86_64`, from any OS. Our releases already hold
the runtime and launcher for every target, with `checksums.txt`.

1. Fetch the target's files into the cache, pinned by hash like `fetchTxiki()`.
2. Compile without running the target's `tjs`. `tjs app compile` copies the
   running exe and appends the app. The layout is build id, sha256 of the zip,
   the zip, its size as 8 bytes little-endian, then `TPK\0`. I wrote one by hand
   from `tjs app pack` output and it ran on macOS. It's private to txiki, so add
   a check that compares ours with `app compile` on every runtime bump.
3. Flip the Windows subsystem byte. Already done in JavaScript.
4. **Icons are the hard part.** `--embed-icon` uses Windows' resource API. A way
   round it: CI ships both exes with a placeholder icon group sized for our
   largest icons, and the build overwrites those bytes. No sections move.
   Resizing the PNG needs `sips` on macOS and a launcher mode on Linux.
5. Pack with our own zip and tar writers, so Linux builds keep their executable
   bit when made on Windows.
6. Then `publish --all-targets` writes one manifest for everything.

macOS apps from other systems: no. They need `codesign`, `iconutil`, `hdiutil`
and notarizing. Step 1 is the answer there.

## 6. Terminals (PTY)

A terminal, an SSH client or an agent front end needs one, and `tjs.spawn` only
has pipes. `node-pty` is one of the most used Electron packages.

**Use a helper mode in the launcher: `launcher --pty`.** It opens the
pseudo-terminal, starts the command, and passes bytes over its own stdin and
stdout. `forkpty` from FFI inside the runtime would fork a process with threads,
which isn't safe. ConPTY has the same shape on Windows, 10 version 1809 and
later.

```js
// backend
const term = app.pty.spawn({ cmd: ['zsh', '-l'], cwd, env, cols: 80, rows: 24 });
term.onData((bytes) => app.push('term', { id: term.id, bytes }));
term.write('ls\r');
term.resize(120, 40);
const { code } = await term.exited;
```

- `spawn` gives us no extra file descriptors, so frame stdin: a type byte, a
  length, then data or a resize. stdout stays raw.
- The hop is cheap. On macOS with the shipped 26.11.0, a few bytes to `cat` and
  back took 0.02 to 0.04 ms once running.
- That same test means **Bug C in TODO-txiki.md is gone on macOS**: small writes
  to a child's stdin now arrive and settle. Run it on Windows and Linux, then
  update that file and look at nib's workaround.
- Output reaches the page as base64 in JSON. Send it in batches every 8 to 16 ms
  and stop reading the PTY when the page falls behind. Measure with `yes` and a
  large `cat`. If it's slow, use the binary path `tiny.files` has.
- Kill the whole process group on close, and on app exit.
- A page that can open a shell can do anything, so the gate must cover `pty.*`.

Steps: POSIX helper, bridge API, an example app with xterm.js, then ConPTY.

## 7. Plugins

Tauri needs plugins because every native call means Rust. Ours can be plain
JavaScript with FFI or a bundled executable, and `resources` and `executables`
ship both. So write down a convention. No loader, no registry, no
`tinyjs add`.

A plugin is an npm package or a folder with:

- `backend.js`, exporting an object of `api` methods, prefixed with its name
- `page.js`, optional, wrapping the calls
- `api.d.ts`, using the registry from section 4
- native files per OS and CPU

```js
import { serial } from 'tinyjs-serial/backend.js';
export const api = { ...serial.api, myMethod };
```

1. Write the docs page: FFI against a sidecar, finding files in dev and in a
   build, `capabilities()` for your own feature, and the `"api"` gate.
2. Build two real ones to test it. Serial ports suit FFI, Bluetooth LE suits a
   sidecar.
3. List community ones on the site.

Open question: npm imports work in a TypeScript backend because esbuild bundles
it. A plain JavaScript backend has no bundling, so there the plugin is a copied
folder. Decide whether that's good enough.

---

# Windows and Linux parity

The routes are worked out in TODO-windows.md and TODO-linux.md. This is only the
order I'd take them in.

| # | what | OS | note |
|---|---|---|---|
| 1 | `system.locale()` | Windows, Linux | small, and Windows has no fallback at all |
| 2 | media keys and now playing | Windows | one job, both use SystemMediaTransportControls |
| 3 | `win.dragOut` | Linux | works on X11 and Wayland |
| 4 | `pickColor` | Windows | try WebView2's `EyeDropper`, three open questions in TODO-windows.md |
| 5 | screenshots and recording on Wayland | Linux | one ScreenCast portal session does both |
| 6 | `wifi` | Windows, Linux | Windows can't report noise |
| 7 | `proxyURL` | Windows | there is no `tiny-media://` handler, but `app://` is already served there |
| 8 | file search | Windows | the Windows Search index, through OLE DB |
| 9 | OCR | Windows | `Windows.Media.Ocr` |
| 10 | share sheet | Windows | `DataTransferManager`, needs a window handle interop |
| 11 | selected text and other apps' windows | Windows | UI Automation, only if asked |
| 12 | `authenticate` | Linux | leave it, polkit is a poor fit |

TODO-windows.md lists `wifi` and now playing under both "Still open" and "Not
planned". Pick one.

Already planned elsewhere: PDF pagination in TODO-pdf.md with #42, and quiet
background windows in TODO-background.md.

---

# Smaller APIs

## Gaps in calls we already have

Found by going through Tauri's 30 official plugins and the npm packages
Electron apps install most. All three shipped in 0.85.0.

- **Hold-to-talk hotkeys:** `tiny.hotkey.onRelease`, `onHotkeyRelease`. Windows
  has no release message, so the launcher polls `GetAsyncKeyState` while a
  hotkey is down. This turned up that Wayland hotkeys had never worked.
- **Launch options:** `onSecondLaunch({ args, cwd })` on Windows and Linux.
  macOS has nothing to pass on: `open` drops the arguments, and the bare
  executable starts a second copy.
- **Uploads:** `tiny.fetch` takes a `signal`. Progress is `app.upload`, through
  `curl`, because txiki says nothing until a body is sent. Its streamed bodies
  are always chunked, and `httpclient.c` writes the chunk framing on HTTP/2 too.
  Backend only: a page never gets to name a file it wasn't given.

## Window properties

Electron has all of these.

| call | macOS | Windows | Linux |
|---|---|---|---|
| `setMaxSize(w, h)` | `contentMaxSize` | `WM_GETMINMAXINFO` | `GDK_HINT_MAX_SIZE` |
| `setAspectRatio(r)` | `contentAspectRatio` | `WM_SIZING` | `GDK_HINT_ASPECT`, X11 only |
| `setOpacity(n)` | `alphaValue` | `WS_EX_LAYERED`, check it with WebView2 | `gtk_widget_set_opacity`, check Wayland |
| `setSkipTaskbar(on)` | no equivalent, use `activation` | `ITaskbarList::DeleteTab` | taskbar hint, X11 only |
| `setContentProtection(on)` | `sharingType = none` | `WDA_EXCLUDEFROMCAPTURE` | none |
| `setKiosk(on)` | presentation options | full screen and topmost | full screen |

- `maxSize` and `aspectRatio` also belong in `win.open()` and in the config.
  Start with those two.
- Content protection is a promise about privacy, so test it hard. I believe
  recent macOS lets ScreenCaptureKit ignore `sharingType`. If so, return `false`
  there and say so.
- Kiosk can't block Ctrl+Alt+Del or the Windows key. The docs must send people
  to Assigned Access for real kiosks.
- macOS only, together in `tiny.macos`: document-edited dot, the file icon in
  the title bar, window tabs.

## App tasks and recent files

One API for three places: the Dock menu, the Windows jump list, and `Actions=`
in the Linux `.desktop` file.

```js
tiny.app.setTasks([{ id: 'new', label: 'New note' }]);   // onTask(id, app)
tiny.app.addRecent('/path/to/file');                     // opens through onOpenFiles
```

- Windows: `ICustomDestinationList` and `SHAddToRecentDocs`. The app id is
  already set. A task starts a new process, so send it through
  `launcher --open`, which finds the running copy.
- macOS: `applicationDockMenu:` and `noteNewRecentDocumentURL:`. Add an
  "Open Recent" role to the menus too.
- Linux: `GtkRecentManager`. Actions are fixed when the `.desktop` file is
  written.
- Recent files only show on Windows for extensions the app registered.
- Thumbnail toolbar buttons, `ThumbBarAddButtons`, go with now playing.

## More system events

`onSystem` has theme, sleep, wake and screens. Add `lock`, `unlock` and
`power`, with a value of `'ac'` or `'battery'`. Then `battery()` needn't be
polled.

| OS | lock and unlock | power |
|---|---|---|
| macOS | `com.apple.screenIsLocked` and `…IsUnlocked`, distributed notifications | `IOPSNotificationCreateRunLoopSource` |
| Windows | `WTSRegisterSessionNotification` | `PBT_APMPOWERSTATUSCHANGE`, next to the sleep code |
| Linux | logind `Lock` and `Unlock`, next to `PrepareForSleep`, else ScreenSaver | UPower `OnBattery` |

A password app wants to lock itself on `lock`, so that's the one to do first.
The accent colour fits here as well: `controlAccentColor`, `UISettings`, and the
`accent-color` key in the Linux settings portal.

## OAuth sign-in

Google refuses to sign people in from an embedded webview, so every app builds
the same loopback flow by hand. All JavaScript, no launcher work.

```js
const token = await app.oauth({
  authorizeUrl, tokenUrl, clientId, scopes: ['email'],
  redirect: 'loopback',            // or 'myapp://auth'
});
```

1. Make the PKCE pair and `state`.
2. Serve one request with `tjs.serve({ listenIp: '127.0.0.1', port: 0 })`. **The
   default `listenIp` is `0.0.0.0`**, which would put it on the network.
3. Open the system browser, check `state`, swap the code for a token, show a
   "you can close this tab" page.
4. Time out, and stop the server either way.

Leave storing the token to `secrets`, and refreshing it to a small helper.

## An encrypted cookie file

The backend's `fetch` with `credentials: 'include'` keeps cookies in
`cookies.txt`, as plain text. Only the user's account can read it, but it's in
backups, and on the USB stick of a portable app. Nobody has asked. Most apps sign
in with tokens, which go in `secrets`, and the
[secrets page](docs/docs/secrets.md) shows how to keep a session cookie there. M.

- Encrypt the file with AES-GCM (`crypto.subtle`), and keep only the key in
  `secrets`. The cookies themselves don't fit: Windows holds 2560 bytes a value.
- libwebsockets reads and writes its own file, so this is a `fetch` of ours that
  does the domain, path, expiry, `Secure` and redirect rules. Mistakes there send
  a login to the wrong site. Test it like the api gate.
- No keyring on Linux: say so, and don't fall back to plain text.
- The key stays on the computer, so a portable app asks for a login on each one.
- What it's worth differs. On a Mac another program has to ask for the key. On
  Windows, and on Linux with the keyring open, a program running as the user
  doesn't, so there it's for backups and lost sticks.
- `getSetCookie()` isn't in txiki 26.11.0. Wait for the version that has it.

## Networks at work

The backend checks certificates against its own list and only reads proxies from
`http_proxy` and `https_proxy`. Behind a company proxy with its own certificate,
the page loads but `tiny.fetch` and updates fail, apart from the GET and HEAD
requests that fall back to the system's curl.

1. Find out whether txiki reads `SSL_CERT_FILE` and the proxy variables per
   request or once at start. Everything else depends on that.
2. Certificates: write the OS's trusted roots to a file at start and point
   `SSL_CERT_FILE` at it, if the user has extra ones.
3. Proxy: read the system setting in the launcher and set the variables.
   `SCDynamicStoreCopyProxies`, `WinHttpGetIEProxyConfigForCurrentUser`,
   `GProxyResolver`. Automatic configuration scripts can wait.

## Printing

`win.print()` opens the dialog. Receipt and label apps want to print without it.
Follow TODO-pdf.md first, since it adds the options object and macOS pages.
Then:

- `tiny.printers()`, and `win.print({ silent: true, printer, copies })`.
- WebView2 has `Print` with settings. macOS has `NSPrintOperation` without its
  panel. WebKitGTK has `webkit_print_operation_print`.
- Never let a wrapped site print silently.

## Browser data and sessions

- **Clear it.** `app.clearBrowsingData({ types, origin })`. All three engines
  have a call for it, and "sign out" in a site wrapper needs more than
  deleting cookies. S.
- **Separate sessions.** `win.open('b', { session: 'work' })` for two accounts
  in one wrapper, and `session: null` for a private window. A
  `WKWebsiteDataStore` per id on macOS 14+, a WebView2 profile, a WebKitGTK
  website data manager. M, and `cookies` has to learn about it.
- **Proxy per session.** Only once sessions exist.

## Web pages inside a window

Electron and Electrobun can put a second webview inside a window. #46 asked
for it and got wrapper mode. A browser, or an app with a site in a
pane, still needs the real thing. L.

- Give each view a window id, so `eval`, `navigate`, `cookies`, `find` and
  events all work through `CMD@<id>`.
- The page places it with a rectangle, and tiny.js follows an element with a
  `ResizeObserver`.
- A native view sits above the page's HTML, so menus can't overlap it. Every
  project with this has the same limit. Document it.
- No `tiny` in it by default, like popups. The gate decides, by the origin the
  launcher stamps.
- Child `WKWebView`, a second WebView2 controller in the same window,
  `GtkOverlay`.

Try it on macOS first, and stop if focus and keyboard handling are bad.

## Better updates

- **Channels.** `publish --channel beta` writes a second manifest, and the app
  picks one. Version comparison already understands `-beta.1`. S.
- **Staged release.** `"rollout": 0.1` in the manifest. The app hashes a random
  id it stores once, so the same people stay in. S.
- **Roll back a version that won't start.** Deno does this, on macOS and Linux.
  `swapBundle` deletes the old version straight after the swap. Keep it until
  the new one has loaded its page, with the old process waiting for that signal
  before it exits. The single-instance lock is the awkward part, since both run
  at once. On Windows the `.update-old` files would have to stay too. M.

## Odds and ends

- **More than 60 fps on macOS.** WKWebView draws near 60 on 120 Hz screens
  unless a private preference is changed. Popular with Tauri users. Offer it as
  a config key, off by default, with a note about the App Store. Measure battery
  use first. S.
- **Liquid glass.** `NSGlassEffectView` as another vibrancy material on
  macOS 26+. S.
- **Spell check.** No code or docs mention it. See what each engine does by
  default. WebKitGTK needs it switched on, with a language. S.
- **Location.** `permissions` knows `'location'`, but nothing says whether
  `navigator.geolocation` works in a page. Test all three before writing any
  native code.
- **Serial, USB and Bluetooth.** Plugins, see section 7. Look at whether
  WebView2 offers Web Serial first.
- **Passkeys.** Skip. They're tied to a web domain, which an app's own page
  doesn't have. Signing in through the browser covers it.
- **A debugger for the backend.** QuickJS has no inspector, so it would be
  upstream work. Better stacks from section 3 help more for less.
- **A comparison page on the site.** The docs link to Tauri once, for phones.
  An honest page with size, memory, languages and gaps would help people choose.

---

# Phones and Tiny Serve

## Phones: still no

`docs/docs/index.md` says phones aren't on the roadmap. I'd leave it.

- **The design doesn't carry over.** We're two processes, and an iOS app can't
  start a second one. The backend would have to run inside the launcher.
- **Two more launchers.** The three we have are 9,700 to 12,300 lines each, and
  parity between them is already most of the work.
- **Much of the API means nothing there.** Of 207 calls in the API map, 67 are
  windows, menus, tray, hotkeys or macOS-only. That's a third before looking at
  audio taps, keystrokes or updates, which the stores handle.
- **It doesn't end.** 5 of the first 11 features listed for Tauri 2.13 are
  phone work, years in.
- **The runtime isn't ready.** txiki got an Android cross-build in June 2026,
  with FFI off and no published binaries. An iOS fix went in this month, but
  nobody has shown it compiling.

What would change my mind: published txiki builds for both, and people asking
for phone versions of apps they already have on tinyjs. The first step would
then be a throwaway Android app with txiki in-process, one webview, and
`api.call` working. Nothing else until that feels good.

## Tiny Serve: the cheaper way onto a phone (#112)

Run the same app as a web server and open it in any browser, phones included.
Wails has this as its "Server Build". Most of it exists: the backend is already
separate from the window, and `tjs.serve` does HTTP, WebSockets and TLS.

1. **`tinyjs serve`, on this machine only. M.** No launcher. Serve the frontend,
   and carry the bridge's messages over a WebSocket. `capabilities()` gives a
   `'web'` table with nearly everything `false`, and calls fall back where the
   browser has an equivalent: clipboard, notifications, file pickers, full
   screen. Listen on `127.0.0.1`, since the default is every interface.
2. **Decide what a remote page may call.** The `"api"` gate trusts the origin a
   launcher stamps, and here there is no launcher. The server has to stamp it.
   Start from an allow list of the app's own `api` methods and no builtins.
   `shell`, `files`, `pty` and `secrets` never go over the network.
3. **Pairing.** Show a QR code in the desktop app. The phone gets a token for
   that device, and the desktop lists devices and can remove them. This gives
   one person their own app on their phone at home, with no accounts.
4. **HTTPS.** Browsers only allow the clipboard, service workers and install to
   home screen over HTTPS, and a home network has no certificate. Tailscale or a
   tunnel solves it. Write that up and don't build our own.
5. **Several users.** Accounts and separate data per person. That's a different
   product, and #112 already calls it the biggest change. Stop before it unless
   there's demand.

**Tiny Sync** is separate and useful without Serve: two desktops sharing data.
Try an existing library in an example app first. TinyBase and RxDB are named in
the issue, and both can bring their own storage. If one works over
`tjs:sqlite` and a WebSocket, a docs page may be all we need.

---

# One (onestack.dev)

React rendered by its own engine with no webview, on web, iOS, macOS, Android
and Linux. It's closer to React Native and Expo than to us.

- Its CLI installs on Windows, but I found no Windows app target in the docs.
- The docs show no tray, global hotkeys, dmg, notarizing or desktop updates.
- Over-the-air updates are iOS only.

Someone building a phone app with a desktop version will pick One. Someone
building a desktop utility won't.

Worth copying: `one check`, `one verify` and `one mcp` make it easy for an agent
to test its own work, which is section 2.

---

# Not doing

| what | who has it | why not |
|---|---|---|
| Small update patches | Deno, Electrobun | our apps are about 6 MB, so there's little to save |
| Bundled Chromium | Electron, others optionally | it's the thing we exist to avoid |
| GPU-drawn UI | Electrobun, Wails, One | a different product |
| Hosted analytics or builds | Electrobun | we'd be running a service |
| A plugin registry | Tauri | npm exists |
| Homebrew for tinyjs | several | declined in #55 |
| Node compatibility | Deno, Electrobun | txiki is what keeps us small |
| Phones | Tauri, Wails, One | above |

# Check before building

Cheap tests that decide whether a plan above works:

- [x] Sign a built `<name>.exe` with a self-signed certificate on Windows. It
      breaks: the app's code no longer runs (2026-12-27).
- [ ] Small stdin writes to a child on Windows and Linux with 26.11.0.
- [ ] Which `libgtk-3-0` name satisfies `Depends` on Ubuntu 24.04 and Debian 13.
- [ ] `setup.exe` through a real browser download with Defender on.
- [ ] Whether `sharingType = none` still hides a window on macOS 27.
- [ ] Whether txiki rereads the proxy and certificate variables after start.
- [ ] `navigator.geolocation` in a page on each OS.
- [ ] Whether a window snapshot works while the window is hidden, on each OS.
- [ ] Window opacity with WebView2, and on Wayland.
