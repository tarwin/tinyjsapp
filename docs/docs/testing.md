---
title: "testing"
---

# testing

<p class="tagline">tests that start your app and use it</p>

`tinyjs test` starts your real app, in its real window, and lets a test click, type and look at what happens. There's nothing to install. It works on macOS, Windows and Linux.

```js
// test/notes.test.js
import assert from 'tjs:assert';

test('adds a note', async ({ launch }) => {
  const app = await launch();
  const win = await app.window();
  await win.type('#title', 'Milk');
  await win.click('text=Add');
  await win.waitFor('1 note');
  assert.eq((await app.call('notes')).length, 1);
});
```

```sh
$ tinyjs test
test/notes.test.js
  ok    adds a note (612 ms)

1 passed, 0 failed
```

Tests are the files under `test/` named `<name>.test.js` or `<name>.test.ts`. [`tinyjs test`](./cli#test) can also run one file, one folder or the tests with a word in their name.

## starting the app {#launch}

`launch()` starts the app the way [`tinyjs dev`](./cli#dev) does, dev server included, but with an empty data folder. [`tiny.store`](./store), `localStorage`, cookies and `paths().data` start out empty and your own data stays out of it. When the test ends, the app is quit and the folder deleted.

| option | |
|---|---|
| `data` | a folder to use for the data and keep. Launch twice with the same one to test what survives a restart |
| `args` | command-line arguments |
| `env` | extra environment variables |

`app.window(id?)` waits until a window is open and its page has loaded, and gives you the window. Without an id it's the main one.

Everything else is real: files your app writes in other places, such as the Documents folder, saved [secrets](./secrets), the clipboard, notifications and the network.

## using a window {#window}

| call | |
|---|---|
| `click(target, { double, button })` | click it. `button: 'right'` for a context menu your page draws |
| `type(target, text, { append, submit })` | replace the text of a field. `submit` presses Enter afterwards |
| `select(target, value)` | choose an option of a `<select>`, by label or value |
| `press(key, target?)` | a key in the page: `'Enter'`, `'Escape'`, `'cmd+k'`. `cmd` is Ctrl on Windows and Linux |
| `waitFor(text)` | wait until the page shows a text |
| `waitFor({ selector, gone })` | wait until something is there, or gone |
| `text(target?)` | the text of an element, the value of a field, or the whole page's text |
| `count(selector)` | how many visible elements match |
| `eval(fn, ...args)` | run a function in the page and get what it returns |
| `outline()` | the page as text: headings, fields and buttons |
| `snapshot(path?)` | a png of the page. Returns `{ path, width, height }` |

A `target` is a CSS selector (`'#save'`), or `'text=Save'` for what an element says or is labelled. Both also find things in open shadow roots.

`click`, `type` and `select` wait up to 5 seconds for the target to be there, visible and enabled, and `click` until nothing covers it. That's why a test rarely needs to sleep. Set another limit with `{ timeout: 10000 }`. When the time is up, the error says what was wrong: `<div#cover> is in front of <button#save> "Save"`.

A function given to `eval` runs in the page, so it can't see the test's variables. Pass them as arguments:

```js
await win.eval((name) => localStorage.getItem(name), 'theme');
```

## outside the page {#app}

| call | |
|---|---|
| `app.call(method, params)` | call a function of the backend's [`api`](./backend#api) |
| `app.answerDialog(answer)` | how to answer the next [dialog](./dialogs) |
| `app.menu(id)`, `app.tray(id?)`, `app.hotkey(id)` | choose a [menu](./menus) or [tray](./tray) item, press a [hotkey](./hotkeys). `tray()` without an id clicks the icon |
| `app.openUrl(url)`, `app.openFiles(paths)`, `app.dropFiles(paths)` | open a [link](./deep-links) or files with the app, drop files on the main window |
| `app.windows()` | the open windows |
| `app.log()` | what the backend printed, page errors, and the dialogs that opened |
| `app.quit()` | quit now |

Dialogs never open in a test. Say how to answer one before the click that opens it: `true` for OK, `false` for Cancel, or the path or text to give. The same goes for `alert`, `confirm` and `prompt` in a page. A dialog you gave no answer for is cancelled, and the log says so.

```js
await app.answerDialog('/tmp/notes.txt');
await win.click('text=Open…');
```

`menu`, `tray`, `hotkey` and the open calls hand your app the event as if it came from the system. They don't test that the system sends it, so a hotkey another program has taken still passes.

## when a test fails {#failures}

```
  FAIL  adds a note (5.4 s)
        "1 note" isn't there (after 5 s)
          at waitFor (test/notes.test.js:9:13)
        picture: .build/test-failures/adds-a-note.png
        the app printed:
          Error: disk full
```

`test.only(name, fn)` runs only that test of the file, and `test.skip(name, fn)` leaves one out. A test fails after 30 seconds; `test(name, { timeout: 60000 }, fn)` gives it longer.

For the checks themselves, `tjs:assert` is built in, with `eq`, `ok`, `is`, `throws` and more. Anything that throws fails the test.

## TypeScript {#typescript}

Name the file `.test.ts` and add one line, which gives you types and completion for everything above:

```ts
import assert from 'tjs:assert';
declare const test: TinyTest;
```

A `.ts` test is bundled first, so it can import your own code and npm packages.

## in CI {#ci}

The tests need a screen. The macOS and Windows machines of GitHub Actions have one. On Linux, `xvfb-run` makes one:

```yaml
- name: Test
  run: |
    if [ "$RUNNER_OS" = Linux ]; then
      sudo apt-get install -y xvfb
      xvfb-run -a tinyjs test
    else
      tinyjs test
    fi
```

[Build in CI](./ci) has the rest of the workflow.

## how real it is {#limits}

The app, the window, the engine and the backend are the real ones. Clicks and keys are not: the page gets the events a click or a key makes, with `isTrusted` set to `false`. Your handlers run, links open, forms submit and boxes tick. Hover styles don't show. What an engine allows only after a real click can be refused, or wait for a person: `navigator.clipboard.readText()` on macOS shows its Paste button and stops there.

None of this is in the app you ship. `tinyjs build` leaves the testing code out, and no setting or environment variable can turn it on.
