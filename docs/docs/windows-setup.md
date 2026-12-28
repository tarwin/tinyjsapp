---
title: "Windows setup"
---

# Windows setup

<p class="tagline">one setup.exe instead of a zip</p>

```sh
tinyjs build --installer
```

On Windows, this also writes `dist/<name>-<version>-setup.exe` (`-arm64-setup.exe` for an ARM build). It's one file people download, open and click **Install** in. It carries your icon, and it's smaller than the app it installs, plus 2 MB for Microsoft's WebView2 installer. Other systems ignore the flag, with a note.

[`tinyjs publish --installer`](./cli#publish) puts it in `dist/publish/` next to the update zip. Give people the setup. [Updates](./auto-update) keep using the zip.

The first build downloads [NSIS](https://nsis.sourceforge.io), the tool that makes the setup, and Microsoft's WebView2 installer, and keeps both. tinyjs checks them every time it uses them.

## what it does {#install}

- Installs for the current Windows account, in `%LOCALAPPDATA%\Programs\<name>`. There's no administrator prompt. It can't install into Program Files, because an app there couldn't [update itself](./auto-update).
- Installs WebView2 if the PC doesn't have it. That needs the internet. If it fails, the app is still installed, and says what's missing when it opens.
- Adds the app to the Start menu, and to **Settings → Apps → Installed apps**.
- Asks people to quit the app first if it's open. Running a newer setup over an older version works, and so does going back.

The uninstaller takes away the app's folder, its shortcuts, and the [links, file types](./deep-links) and [login item](./shell#launchAtLogin) the app registered. Saved data stays unless they tick **Also delete its settings and saved data**. That box only shows when the app's [`id`](./config#id) has a dot in it, like `com.example.notes`: a plain word could be the name of another program's folder. [Secrets](./secrets) stay in Windows' own Credential Manager. A [portable](./portable-apps) data folder inside the app's folder stays too.

## settings {#settings}

```json
{
  "installer": {
    "publisher": "Your name",
    "license": "LICENSE.txt",
    "desktopShortcut": true
  }
}
```

All of them are optional. `publisher` is the name Windows Settings shows. `license` is a `.txt`, `.md` or `.rtf` file people must accept first. The text of the setup is in English.

## without the windows {#silent}

`setup.exe /S` installs with nothing on screen, for scripts and company rollouts. `/D=C:\some\folder`, last and without quotes, installs into a folder named after your app inside that one. `uninstall.exe /S` uninstalls and keeps the saved data.

| exit code | |
|---|---|
| `0` | done |
| `1` | the person cancelled |
| `2` | the app is open, the folder holds another program or other files, or this version of Windows can't run the app |

## warnings and signing {#signing}

Windows shows "Windows protected your PC" the first time someone opens an unsigned download. **More info → Run anyway** gets past it. Virus scanners sometimes guess wrong about unsigned programs too, so try the finished setup on a PC that isn't yours.

You can sign the setup with your own certificate, after the build:

```powershell
signtool sign /fd SHA256 /tr http://timestamp.digicert.com /td SHA256 dist\myapp-1.0.0-setup.exe
```

Don't sign `<name>.exe`. What it runs is stored at the end of that file, and a signature added after it stops the app from starting.

## moving from another framework {#moving}

Electron apps often install to the same folder. If your old app has the same name, the setup won't write over it, and asks people to uninstall it first.
