---
title: "portable apps"
---

# portable apps

<p class="tagline">keep an app's data in a folder beside it</p>

Normally an app's data lives in the user's profile, away from the app. A portable app keeps it in a folder of its own, so you can move the two together, carry them on a USB stick, or delete both at once.

"Portable" promises less than it sounds like. Files move; logins, saved secrets and permissions often don't, and it differs on each OS. Read [what moves](#what-moves) before you tell people your app is portable.

| | |
|---|---|
| **Windows** | supported. Sign-ins probably won't follow the app to another PC |
| **macOS** | supported, with one extra step for downloaded apps. Uses a private WebKit call |
| **Linux** | supported. The folder goes beside the app's folder, not inside it |

## turn it on {#turn-it-on}

It takes two things. You allow it in tinyjs.json:

```json
{ "portable": true }
```

Then **whoever uses the app creates the folder**, with the app closed:

::: tabs
== Windows
A folder called `data`, in the same folder as the exe:

```text
MyApp\
  myapp.exe
  launcher.exe
  app-files\
  data\            ← create this
```

== macOS
A folder named after the app's [`title`](./config#title) plus `Data`, beside the `.app`, not inside it:

```text
Apps/
  My App.app
  My App Data/     ← create this
```

A downloaded app must also be [moved once in Finder](#macos) first.

== Linux
A folder named after the app's [`title`](./config#title) plus `Data`, beside the app's folder, not inside it:

```text
Apps/
  MyApp/
    myapp
    launcher
    app-files/
  My App Data/     ← create this
```

Updates replace the whole app folder, so a folder inside it would be lost.
:::

The app looks for the folder each time it starts. If it's there, the app is portable; if not, data goes in the usual place. The same build works both ways, and the app never creates the folder itself.

To use another name, give a string: `{ "portable": "userdata" }`. On macOS and Linux it sits beside the app, so make it unique to your app: other apps may sit in the same folder.

`tinyjs dev` is never portable. Test with a built app, and note that `tinyjs build` clears `dist/`, including a `data` folder you made there. On Linux the folder for `dist/` goes in your project folder, beside `dist/`.

## check that it worked {#check}

If the app can't use the folder, it still runs, with its data in the usual place. Nothing on screen says so. Show the location somewhere in your app, such as an About or settings page:

```js
const { data } = await tiny.app.paths();
// Windows, portable: D:/MyApp/data
// Windows, not:      C:\Users\me\AppData\Roaming/com.example.myapp
// Linux, portable:   /media/me/STICK/My App Data
```

The app won't use a folder that:

- it can't write to, such as one in `C:\Program Files`
- is a link (or a junction, on Windows)
- belongs to another user account, except on a USB drive
- is on a network drive, or has a very long path (Windows)

## what moves {#what-moves}

| | Windows | macOS | Linux |
|---|---|---|---|
| [`store`](./store), [`paths()`](./shell#paths) `data`, `cache`, `logs` | yes | yes | yes |
| `localStorage`, IndexedDB | yes | yes | yes |
| the backend's [`localStorage` and cookies](./txiki#storage) | yes | yes | yes |
| cookies and site logins, same computer | yes | yes | yes |
| cookies and site logins, **another computer** | **expect to sign in again** | the files move, but a site may still ask | the files move, but a site may still ask |
| [`secrets`](./secrets) | **no**, in Credential Manager | **no**, in the Keychain | **no**, in the keyring |
| camera, microphone and other permissions | asked again on another computer | asked again on another computer | asked again on another computer |
| files your code saves elsewhere | no | no | no |

WebView2 is built on Chromium, which encrypts cookies with a key belonging to the Windows account. Another PC, or another account on the same one, can't read them.

If your app keeps a sign-in token in `secrets`, plan for it to be missing: ask the user to sign in again instead of failing.

Each OS's data folder is separate. One stick can carry every version of your app, but they won't share data.

## who can read it {#who-can-read-it}

The profile folder is protected by the user's account. A folder you can carry isn't protected in the same way.

- **On the computer's own disk**, the app makes the folder private to the current user. Administrators (root, on Linux) can still read it.
- **On a USB drive**, anyone holding the drive can read the data. Encrypt the drive if that matters.
- **Never share a copy of the app with a data folder that's been used.** It holds that person's data and possibly their logins. To share the app, send a fresh build: [`tinyjs publish`](./cli#publish) always makes a clean one.

## moving and deleting {#moving}

- **Quit the app first**, before moving the folder or unplugging the drive. The webview writes while the app runs, and a copy made halfway can be damaged.
- **Move the app and its folder together.** Without the folder, the app starts with whatever is in the usual place.
- **Turning it on doesn't bring existing data along.** The app starts empty. Your old data stays in the usual place, and comes back if you remove the folder.
- **[Updates](./auto-update) keep the folder.** The app does need to be somewhere it can replace itself.

Deleting the app and its folder removes nearly everything. These can stay behind: `secrets`, a [launch at login](./shell#launch-at-login) entry, small settings the OS keeps about any app, and on Windows a Start Menu shortcut if the app showed a notification. Apps built with tinyjs 0.85 and older also left a copy of themselves in `~/.tjs/tpk_cache`. A newer version of the app removes it, unless its backend saved something there.

## Windows {#windows}

**Where to put it:** a folder you own, such as one in Documents, or a USB drive. Not `C:\Program Files`, where the app can't write.

A portable copy stays out of the way of an installed one:

- It runs alongside the installed copy, each with its own data.
- It doesn't register [links or file types](./deep-links), since those would break when the folder moves. So `myapp://` links don't open a portable copy, **including sign-ins that return to the app through one**. If yours does that, come back to `http://127.0.0.1` instead, which [`app.oauth`](./oauth#redirect) does by default.
- It doesn't add a Start Menu shortcut at first run. Windows needs one to show [notifications](./notifications), so the first notification adds it if there isn't one already.

The other computer needs the WebView2 runtime. Windows 11 includes it; some Windows 10 PCs don't have it. Without it, the app says so and offers Microsoft's download page.

## macOS {#macos}

**A downloaded app must be moved before it can be portable.** Until then, macOS may run it from a hidden temporary location, where it can't see the folder beside it. In Finder, drag the `.app` by itself to another folder, then create the data folder next to it there.

- **In `/Applications`**, creating the folder can need an administrator. A folder in your home directory is simpler.
- **In Documents, Desktop, Downloads or on a USB drive**, macOS may ask whether the app can use files there. If the user refuses, the app uses the usual place.
- **On another Mac**, Gatekeeper checks the app again. [Sign and notarize it](./config#signing) or people will be warned about it.
- **Links and file types** still work, but if there are two copies of the app, macOS picks which one opens.
- **The bare `dist/<name>` executable and the [`--cli` shim](./deep-links#command-line)** are never portable, so they use different data from a portable `.app`.

Apple has no public way to choose where WebKit keeps its data, so tinyjs uses a private one. If a future macOS removes it, the app goes back to the usual place, and data in the folder stays there but isn't loaded. Keep anything people can't afford to lose somewhere they can export it from. Private calls are also a reason for the Mac App Store to reject an app.

## Linux {#linux}

**Where to put it:** a folder you own, or a USB drive formatted as ext4 or exFAT. A FAT32 stick usually mounts with nothing marked executable, so the app won't start from one at all, portable or not.

A portable copy stays out of the way of an installed one, as on Windows:

- It runs alongside the installed copy, each with its own data.
- It writes no `.desktop` entry, so it isn't in the app menu and doesn't register [links or file types](./deep-links): `myapp://` links don't open it, **including sign-ins that return to the app through one** (use [`http://127.0.0.1`](./oauth#redirect)).
- Without a `.desktop` entry, some desktops (GNOME on Wayland, for one) show a generic icon for its window in the dock.

The folder can't be a link, and must belong to the current user. The other computer needs the same libraries as any tinyjs app: GTK 3 and WebKitGTK 4.1.

## tell your users {#tell-your-users}

Most people won't expect any of this. Something like this in a README, shipped with [extras](./extras), covers it:

```text
Running My App as a portable app

1. Quit My App.
2. Windows: create a folder called "data" next to myapp.exe.
   Mac: drag My App to another folder in Finder, then create a folder
   called "My App Data" next to it.
   Linux: create a folder called "My App Data" next to the MyApp folder.
3. Open My App. It starts empty and keeps its data in that folder.

- Always quit My App before moving it or unplugging the drive.
- On another computer you may need to sign in again.
- Anyone who has the folder can read what's in it. Don't share it.
```
