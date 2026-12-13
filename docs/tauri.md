# Installing a Tauri app with SetupBuilder

This guide replaces the Windows installers that Tauri 2 makes (an NSIS
`setup.exe` and an MSI) with one SetupBuilder setup that:

- has your own HTML page, which asks **Only for me** or **For everyone**,
- is what the app's built-in updater downloads and runs,
- takes over copies that were installed with Tauri's installers, without the
  user having to do anything.

The complete example is the `tauri` folder in `Examples` next to SetupBuilder.exe,
or [`example/tauri`](https://github.com/TheBlueBurger/win-installer/tree/main/example/tauri)
in the source repository. It needs SetupBuilder 2.8.0 or newer.

| File | What |
|---|---|
| `App.setup` | The SetupBuilder project |
| `build.ps1` | Builds the setup with the app's version, signs it, and writes `latest.json` |
| `ui\` | The page for installing and uninstalling |

## Set it up

1. Copy the folder into your Tauri project as `installer`.
2. In `App.setup`, change the name, publisher, website, icon and the file name
   `myapp.exe`. Set `AppId` to the `identifier` from `tauri.conf.json`.
3. Change the `APP` block at the top of `ui\app.js` to match.
4. Build the app without Tauri's installers, then the setup:

   ```powershell
   npm run tauri build -- --no-bundle
   .\installer\build.ps1 -Exe src-tauri\target\release\myapp.exe
   ```

`--no-bundle` leaves only the program. Its web files are inside the exe, but
`bundle.resources` and `bundle.externalBin` (sidecars) are not: add those to
`[Files]` yourself, in the places where Tauri would put them.

## What the settings do

```ini
InstallScope=preferuser         ; both scopes are possible, "only for me" first
CustomUIAsksScope=yes           ; the page asks, not a Windows dialog
DefaultDirName={autopf}\My App
CustomUI=ui
CustomUIFallback=no             ; a Tauri app needs WebView2 anyway
CustomUISilent=yes              ; the page also runs for updates and silent installs
```

- **The folder** is for new installations. A copy from Tauri's installers is
  taken over in its own folder (see [below](#copies-from-tauris-installers)).
  Put the same folder in `programFiles` at the top of `ui\app.js`.
- **WebView2:** Windows 11 has it. Where it is missing, setup says so and offers
  the download.
- **License:** set `LicenseFile` and the first page gets a link that shows it
  (`setup.info.license`). The user does not have to accept it; add a checkbox to
  `welcome()` if yours needs that.
- **Opening the app:** the `[Run]` entry has no `skipifsilent`, so the app opens
  again after an update.

## Updates from inside the app

The updater plugin needs no changes in the app. It downloads `latest.json`,
checks the signature of the setup against the `pubkey` in `tauri.conf.json`, and
starts it like this before the app exits:

```
MyApp_1.1.0_x64-setup.exe /P /R /UPDATE /ARGS
```

| Switch | In a SetupBuilder setup |
|---|---|
| `/P` | Passive: `setup.info.unattended` is `"passive"`. The example shows its progress and closes by itself |
| `/UPDATE` | Only update: `setup.info.update` is `true`. The example closes with exit code 3 if there is no copy to update |
| `/R`, `/ARGS` | Ignored. The `[Run]` entry opens the app, without the old arguments |

That is the default `installMode`, `passive`. With `quiet` the updater passes `/S`
instead, and the example's page stays hidden unless it needs an answer.

### Publish an update

`build.ps1` signs the setup with the updater's private key and writes
`latest.json` when you say where the files will be:

```powershell
$env:TAURI_SIGNING_PRIVATE_KEY_PATH = "$HOME\.tauri\myapp.key"
$env:TAURI_SIGNING_PRIVATE_KEY_PASSWORD = '...'
.\installer\build.ps1 -Exe src-tauri\target\release\myapp.exe -BaseUrl https://example.com/download
```

Upload the setup and `latest.json` to where `endpoints` in `tauri.conf.json`
points. If `latest.json` also has entries for macOS and Linux, merge the Windows
ones into it. Each is used by a different kind of copy:

| Entry | Used by |
|---|---|
| `windows-x86_64` | Copies from this setup, and any copy without an entry of its own |
| `windows-x86_64-nsis` | Copies from Tauri's `setup.exe` |
| `windows-x86_64-msi` | Copies from Tauri's MSI |

The updater accepts an `.exe` for all three: it looks at the file, not at the name
of the entry. Leave the `-msi` entry on the MSI if you want to keep those copies on it.

> This signature is the updater's own. It does not replace Authenticode signing,
> which Windows checks: see **Build > Code Signing** in SetupBuilder. Sign with
> Authenticode first (SetupBuilder does that while building), because it changes
> the file.

### With GitHub Actions and tauri-action

[`tauri-action`](https://github.com/tauri-apps/tauri-action) builds and uploads only the
installers that Tauri makes, and fails when there are none. So leave macOS and Linux to it,
take Windows out of its matrix, and build Windows in a job of its own:

```yaml
jobs:
  release:                  # tauri-action for macOS and Linux
    # ...
      - uses: tauri-apps/tauri-action@v1
        with:
          tagName: v__VERSION__
          releaseDraft: true

  windows:
    needs: release          # after the others, see below
    runs-on: windows-latest
    permissions:
      contents: write
    outputs:
      tag: ${{ steps.setup.outputs.tag }}
    env:
      GH_TOKEN: ${{ secrets.GITHUB_TOKEN }}
    steps:
      - uses: actions/checkout@v5
      - uses: actions/setup-node@v5
        with:
          node-version: lts/*
      - uses: dtolnay/rust-toolchain@stable
      - run: npm ci
      - run: npm run tauri build -- --no-bundle

      - name: Install SetupBuilder
        shell: pwsh
        run: |
          gh release download -R TheBlueBurger/win-installer -p SetupBuilderSetup.exe -D "$env:RUNNER_TEMP\sb"
          if ($LASTEXITCODE) { throw 'Downloading SetupBuilder failed.' }
          $p = Start-Process "$env:RUNNER_TEMP\sb\SetupBuilderSetup.exe" -ArgumentList '/S', '/NORUN' -Wait -PassThru
          if ($p.ExitCode) { throw "Installing SetupBuilder failed ($($p.ExitCode))." }

      - name: Build and sign the setup, and add it to the release
        id: setup
        shell: pwsh
        env:
          TAURI_SIGNING_PRIVATE_KEY: ${{ secrets.TAURI_SIGNING_PRIVATE_KEY }}
          TAURI_SIGNING_PRIVATE_KEY_PASSWORD: ${{ secrets.TAURI_SIGNING_PRIVATE_KEY_PASSWORD }}
        run: |
          $exe = 'src-tauri\target\release\myapp.exe'
          $tag = 'v' + (Get-Item $exe).VersionInfo.ProductVersion
          gh release download $tag -p latest.json -D "$env:RUNNER_TEMP\others"
          if ($LASTEXITCODE) { throw "The release $tag has no latest.json." }
          .\installer\build.ps1 -Exe $exe -Merge "$env:RUNNER_TEMP\others\latest.json" `
            -BaseUrl "https://github.com/$env:GITHUB_REPOSITORY/releases/download/$tag"
          $setup = Get-Item installer\Output\*_x64-setup.exe
          gh release upload $tag $setup.FullName installer\Output\latest.json --clobber
          if ($LASTEXITCODE) { throw 'Uploading failed.' }
          "tag=$tag" >> $env:GITHUB_OUTPUT

  publish:                  # optional: without it, publish the draft yourself
    needs: [release, windows]
    runs-on: ubuntu-latest
    permissions:
      contents: write
    steps:
      - run: gh release edit "${{ needs.windows.outputs.tag }}" --draft=false -R "$GITHUB_REPOSITORY"
        env:
          GH_TOKEN: ${{ secrets.GITHUB_TOKEN }}
```

- **`latest.json`** is one file in the release, with an entry per platform. Every
  `tauri-action` job downloads it, adds its own entries and uploads it again.
  `-Merge` does the same for Windows and keeps the other entries. It must not run at
  the same time as the others, or one could undo the other's change: hence
  `needs: release`.
- **macOS and Linux can undo each other's entries too** when their jobs end at the same
  time. Add `max-parallel: 1` under `strategy:` in the `release` job, so they run one by one.
- **If Windows fails to build,** the release is still a draft. Nobody sees it, and
  installed copies keep looking at the last published release. Fix it and use
  **Re-run failed jobs**. Without `releaseDraft: true`, there would be a public
  release that has nothing for Windows.
- **For Windows only,** leave out `release` and `-Merge`, and create the draft with
  `gh release create $tag --draft` before the upload.
- Name a version after `gh release download` (`v2.8.2`, say) to always build with the
  same SetupBuilder.
- Add `installer/bin/` and `installer/Output/` to `.gitignore`.

## Copies from Tauri's installers

Setup does not see those as installed: they are registered under other names in
Settings > Apps. The page looks for them itself (`findOld()` in `ui\app.js`):

| Installer | Registered under |
|---|---|
| `setup.exe`, for the current user | `HKCU\…\Uninstall\<product name>` |
| MSI | `HKLM\…\Uninstall\{product code}`, with a new code for every version |

It compares the name and the publisher, so another app of the same name is left
alone. Tauri's default publisher is the second part of the identifier (`example`
in `com.example.myapp`). Check what yours is called:

```powershell
Get-ItemProperty HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\*, HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\* |
  Where-Object DisplayName -eq 'My App' | Select-Object DisplayName, Publisher, UninstallString
```

Then it takes the copy over, in the same folder, so shortcuts and pinned icons
keep working. How depends on the installer:

| | Steps | If installing fails |
|---|---|---|
| `setup.exe` | 1. Install over the old files. 2. Delete the old entry from Settings > Apps, without running the old uninstaller | Setup puts the old files back: the old copy still works |
| MSI | 1. Uninstall the MSI. 2. Install in the same folder | The app is gone until setup is run again. Its data stays |

An MSI must go first: Windows Installer keeps its own record of it, which only an
uninstall removes, and that deletes the program. So before it does, the page makes
sure that the app is closed and that there is enough free space.

An old copy in another folder is uninstalled after the new one is in. That
happens when the user changes between "Only for me" and "For everyone".
- **The scope stays the same.** After the MSI the page suggests "For everyone", and
  an update uses that, so Windows asks for permission once.
- **The app's data stays.** It is in `%APPDATA%\<identifier>` and
  `%LOCALAPPDATA%\<identifier>`, which no uninstaller touches unless the user asks.
- **No extra rights.** The old `setup.exe` copy is in a folder users can change. When
  setup runs with administrator rights, it starts that uninstaller with
  `asUser: true`, so that nothing in that folder gets those rights.
- `setup.exe` with `"installMode": "perMachine"` or `"both"` can also be registered under
  HKLM. The example does not look there.

## Uninstalling

The same page is the uninstaller (`setup.info.mode` is `"uninstall"`). It removes
the app, and its data only if the user ticks **Also delete my data and settings**.
A silent uninstall (`uninstall.exe /S`) never deletes it. After an uninstall for
everyone, other users' data stays too.

## Test it

Use a separate identifier and name for tests, so that your own copy of the app
stays as it is. [updates.md](updates.md) has a general checklist. For this setup,
also try:

- an update started by hand: open the app, then run the new setup with
  `/P /R /UPDATE` and close the app;
- an update over a copy from Tauri's `setup.exe`, and over one from the MSI;
- answering **No** when Windows asks for permission.

For the real thing, build the app with an `endpoints` entry on your own PC and a
test key. The updater only accepts `http://` addresses with
`"dangerousInsecureTransportProtocol": true`, which is for such tests only:

```json
{
  "plugins": {
    "updater": {
      "endpoints": ["http://127.0.0.1:8000/latest.json"],
      "pubkey": "<public key of the test key>",
      "dangerousInsecureTransportProtocol": true
    }
  }
}
```

Save that as `test.conf.json` and build with
`npm run tauri build -- --no-bundle --config test.conf.json`.

The page's API is described in [webui.md](webui.md).
