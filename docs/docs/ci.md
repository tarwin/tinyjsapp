---
title: "build in CI"
---

# build in CI

<p class="tagline">every system from one tag</p>

[`tinyjs build`](./cli#build) builds for the system it runs on. To ship for the others you don't need to own them: GitHub Actions has macOS, Windows and Linux machines, for both Intel and ARM. The workflow below builds your app on each one, merges the [update manifests](./auto-update#manifest), and puts everything on a draft release for you to try before anyone else sees it.

It works for public and private repositories. Public ones run for free; private ones use your plan's minutes, and macOS minutes cost more than the others.

## the workflow {#workflow}

Save this as `.github/workflows/release.yml` in your app's repository, with `tinyjs.json` at the top level:

```yaml
name: release

# Push a tag that matches "version" in tinyjs.json (v1.2.0 for 1.2.0) to build
# for every system and collect the files on a draft release.
# The "Run workflow" button builds without making a release.
on:
  push:
    tags: ['v*']
  workflow_dispatch:

permissions:
  contents: read

env:
  TINYJS_VERSION: v0.87.1 # the tinyjs release to build with

jobs:
  build:
    name: ${{ matrix.name }}
    runs-on: ${{ matrix.runner }}
    strategy:
      matrix:
        include:
          - { name: macos, runner: macos-26, flags: --universal --dmg }
          - { name: windows-x64, runner: windows-latest, flags: --installer }
          - { name: windows-arm64, runner: windows-11-arm, flags: --installer }
          - { name: linux-x64, runner: ubuntu-24.04 }
          - { name: linux-arm64, runner: ubuntu-24.04-arm }
    defaults:
      run:
        shell: bash
    env:
      SIGN_MAC: ${{ matrix.name == 'macos' && secrets.MACOS_CERTIFICATE != '' }}
    steps:
      - uses: actions/checkout@v7

      - name: Check that the tag matches tinyjs.json
        if: github.ref_type == 'tag' && runner.os == 'Linux'
        run: |
          version=$(jq -r .version tinyjs.json)
          if [ "v$version" != "$GITHUB_REF_NAME" ]; then
            echo "::error::the tag is $GITHUB_REF_NAME but tinyjs.json says $version"
            exit 1
          fi

      - name: Install tinyjs (macOS and Linux)
        if: runner.os != 'Windows'
        run: |
          if [ "$RUNNER_OS" = Linux ]; then
            sudo apt-get update
            sudo apt-get install -y libwebkit2gtk-4.1-0
          fi
          curl -fsSL https://tinyjs.app/install | sh
          echo "$HOME/.tinyjs" >> "$GITHUB_PATH"

      - name: Install tinyjs (Windows)
        if: runner.os == 'Windows'
        shell: pwsh
        run: |
          irm https://tinyjs.app/install.ps1 | iex
          "$env:LOCALAPPDATA\tinyjs" >> $env:GITHUB_PATH

      - name: Install npm packages
        if: hashFiles('package-lock.json') != ''
        run: npm ci

      - name: Load the Mac signing certificate
        if: env.SIGN_MAC == 'true'
        env:
          CERTIFICATE: ${{ secrets.MACOS_CERTIFICATE }}
          CERTIFICATE_PASSWORD: ${{ secrets.MACOS_CERTIFICATE_PASSWORD }}
          APPLE_ID: ${{ secrets.APPLE_ID }}
          APPLE_TEAM_ID: ${{ secrets.APPLE_TEAM_ID }}
          APPLE_APP_PASSWORD: ${{ secrets.APPLE_APP_PASSWORD }}
        run: |
          keychain="$RUNNER_TEMP/signing.keychain-db"
          password=$(uuidgen)
          security create-keychain -p "$password" "$keychain"
          security set-keychain-settings -lut 21600 "$keychain"
          security unlock-keychain -p "$password" "$keychain"

          echo "$CERTIFICATE" | base64 --decode > "$RUNNER_TEMP/certificate.p12"
          security import "$RUNNER_TEMP/certificate.p12" -k "$keychain" \
            -P "$CERTIFICATE_PASSWORD" -T /usr/bin/codesign
          rm "$RUNNER_TEMP/certificate.p12"
          security set-key-partition-list -S apple-tool:,apple: -s -k "$password" "$keychain" > /dev/null
          security list-keychains -d user -s "$keychain" login.keychain-db

          identity=$(security find-identity -v -p codesigning "$keychain" |
            sed -n 's/.*"\(Developer ID Application: .*\)".*/\1/p' | head -n 1)
          if [ -z "$identity" ]; then
            echo "::error::MACOS_CERTIFICATE has no Developer ID Application certificate"
            exit 1
          fi
          xcrun notarytool store-credentials ci --keychain "$keychain" \
            --apple-id "$APPLE_ID" --team-id "$APPLE_TEAM_ID" --password "$APPLE_APP_PASSWORD"

          echo "TINYJS_SIGN_IDENTITY=$identity" >> "$GITHUB_ENV"
          echo "TINYJS_NOTARY_PROFILE=ci" >> "$GITHUB_ENV"
          echo "TINYJS_NOTARY_KEYCHAIN=$keychain" >> "$GITHUB_ENV"

      - name: Build
        run: tinyjs publish ${{ matrix.flags }}

      - name: Notarize
        if: env.SIGN_MAC == 'true'
        run: tinyjs notarize --dmg

      - uses: actions/upload-artifact@v7
        with:
          name: ${{ matrix.name }}
          path: |
            dist/publish/*
            dist/*.dmg
          if-no-files-found: error

  release:
    needs: build
    if: github.ref_type == 'tag'
    runs-on: ubuntu-24.04
    permissions:
      contents: write
    steps:
      - uses: actions/checkout@v7

      - uses: actions/download-artifact@v8
        with:
          path: parts

      - name: Merge the update manifests
        run: |
          mkdir files
          find parts -type f ! -name manifest.json -exec mv {} files/ \;
          find parts -name manifest.json -exec cat {} + |
            jq -s 'reduce .[] as $part ({}; . * $part) | del(.signed)' > files/manifest.json
          cat files/manifest.json

      - name: Make a draft release
        env:
          GH_TOKEN: ${{ github.token }}
        run: gh release create "$GITHUB_REF_NAME" files/* --draft --verify-tag --generate-notes
```

Things to change:

- **`TINYJS_VERSION`** is the tinyjs release every machine builds with. Raise it when you update tinyjs yourself.
- **The `matrix` list** has one line per build. Delete the systems you don't ship.
- **`npm ci`** runs when there's a `package-lock.json`. With pnpm, yarn or bun, change that step to install the manager and your packages.
- **Release notes** for the update prompt: add `--notes-file NOTES.md` after `tinyjs publish`, with the file in your repository.

## make a release {#release}

1. Set the new `version` in tinyjs.json and commit it.
2. Push a tag with the same number:
   ```sh
   git tag v1.2.0
   git push origin main v1.2.0
   ```
3. When the workflow finishes, open your repository's Releases page. The draft has a file for each system. Download them and try them.
4. Press **Publish release**. Until then nobody else can download the files, and no app sees the update.

| file | for |
|---|---|
| `myapp-1.2.0.dmg` | Mac downloads, Apple silicon and Intel |
| `myapp-1.2.0-setup.exe`, `-arm64-setup.exe` | Windows downloads: a [setup](./windows-setup) |
| `myapp-1.2.0-win.zip`, `-win-arm64.zip` | Windows [updates](./auto-update), and people who'd rather not install |
| `myapp-1.2.0-linux-x86_64.tar.gz`, `-linux-arm64.tar.gz` | Linux downloads and updates |
| `myapp-1.2.0.zip` | Mac [updates](./auto-update#macos) only. Give people the dmg |
| `manifest.json` | what installed apps check |

To try the builds without a release, open the Actions tab, pick the workflow and press **Run workflow**. The files are attached to the run.

### updates from GitHub Releases {#updates}

For [auto-update](./auto-update), point `update.url` at the latest release:

```json
{ "update": { "url": "https://github.com/you/myapp/releases/latest/download/manifest.json", "auto": "launch" } }
```

GitHub's `latest` skips drafts and anything marked as a pre-release, so tick **Set as a pre-release** when you publish a beta. The repository has to be public: a private one asks for a sign-in, which apps can't do. For a private app, upload the release's files to a host of your own and use that address.

## sign the Mac app {#macos}

Without a signature, Gatekeeper blocks the app on other people's Macs. Once these secrets exist, the workflow signs and [notarizes](./cli#notarize) the dmg. You need a **Developer ID Application** certificate and an app-specific password; [notarize](./cli#notarize) says how to get both.

| secret | |
|---|---|
| `MACOS_CERTIFICATE` | the certificate and its private key, as base64 |
| `MACOS_CERTIFICATE_PASSWORD` | the password you gave the `.p12` file |
| `APPLE_ID` | your Apple ID's email address |
| `APPLE_TEAM_ID` | the ten characters in brackets at the end of the certificate's name |
| `APPLE_APP_PASSWORD` | the app-specific password |

To get the certificate out, open Keychain Access, find it under **My Certificates**, choose **Export**, and save it as a `.p12` with a password. Then add the secrets in the repository's Settings, under **Secrets and variables → Actions**, or with GitHub's `gh` tool:

```sh
base64 -i certificate.p12 | gh secret set MACOS_CERTIFICATE
gh secret set MACOS_CERTIFICATE_PASSWORD    # asks for the value
```

Delete the `.p12` afterwards. The workflow reads the certificate's name from the certificate, so it doesn't need `signIdentity`. If tinyjs.json has a `signIdentity` and the secrets are missing, the Mac build fails, because the runner doesn't have that certificate.

## signed updates {#signed-updates}

With [signed updates](./signed-updates), every build needs the update key, and the merged manifest has to be signed again. Add the key as a secret:

```sh
base64 -i update-private.der | gh secret set UPDATE_PRIVATE_KEY
```

In the `build` job, add this step before **Build**:

```yaml
      - name: Load the update key
        env:
          UPDATE_PRIVATE_KEY: ${{ secrets.UPDATE_PRIVATE_KEY }}
        run: |
          echo "$UPDATE_PRIVATE_KEY" | base64 --decode > "$RUNNER_TEMP/update-private.der"
          echo "TINYJS_UPDATE_PRIVATE_KEY_FILE=$RUNNER_TEMP/update-private.der" >> "$GITHUB_ENV"
```

In the `release` job, add these two after **Merge the update manifests**:

```yaml
      - name: Install tinyjs
        run: |
          sudo apt-get update
          sudo apt-get install -y libwebkit2gtk-4.1-0
          curl -fsSL https://tinyjs.app/install | sh
          echo "$HOME/.tinyjs" >> "$GITHUB_PATH"

      - name: Sign the merged manifest
        env:
          UPDATE_PRIVATE_KEY: ${{ secrets.UPDATE_PRIVATE_KEY }}
          TINYJS_UPDATE_PRIVATE_KEY_FILE: ${{ runner.temp }}/update-private.der
        run: |
          echo "$UPDATE_PRIVATE_KEY" | base64 --decode > "$TINYJS_UPDATE_PRIVATE_KEY_FILE"
          tinyjs publish --sign-manifest files/manifest.json
```

If you use `--expires` or `--signed-only`, put them on this last command and not on the builds. Apps with a pinned key refuse a merged manifest that wasn't signed again.

## who can use the secrets {#secrets}

Anyone who can push to the repository can change the workflow and use its secrets. If you wouldn't give all of them your certificate and update key, put the secrets in a [GitHub environment](https://docs.github.com/en/actions/how-tos/deploy/configure-and-manage-deployments/manage-environments) with required reviewers instead of the repository's own secrets, and add `environment: release` (or whatever you named it) to both jobs. A build then waits until a reviewer approves it.

## Windows {#windows}

tinyjs doesn't sign Windows builds, so Windows can warn people the first time they open a download. You can [sign the setup](./windows-setup#signing) with your own certificate.

**Don't sign `<name>.exe` yourself.** The app is stored at the end of that file, and a signature added after it stops the app from starting.

## Linux {#linux}

Your app runs on the same Linux versions whichever Ubuntu the workflow uses, because the build copies tinyjs's own ready-made binaries: Ubuntu 22.04, Debian 12 and newer. That's not true of programs you compile yourself for [executables](./executables). Build those on the oldest system you support.
