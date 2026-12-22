# Shipping updates

How to release a new version of your app so that it installs cleanly over the
one your users already have. A new version is simply a new setup built from
the same project: users run it (or your app runs it for them), and it updates
the existing installation in place.

## Checklist for every new version

1. **Raise `AppVersion`.** It is what Settings > Apps shows and what the
   installer's file version is made of. Setup compares it with the installed
   version: an older setup run later asks before it replaces a newer
   installation, and a silent one refuses with exit code `4`
   (`/ALLOWDOWNGRADE` overrides that). Only the numbers at the start count
   (`2.6.1` in `2.6.1 beta`). A setup without a Settings > Apps entry
   (`CreateUninstallRegKey=no`) has no installed version to compare with.
2. **Keep `AppId` exactly the same.** Setup finds the existing installation by
   `AppId`: its Settings > Apps entry, its install folder and its
   `uninstall.dat`. A different `AppId` installs a second copy next to the
   first one, with its own entry in Settings > Apps.
3. **Keep `InstallScope` the same** (or use `preferuser`/`preferglobal`). A
   per-user and an all-users installation are separate installations. With
   `preferuser` and `preferglobal`, setup updates the existing installation
   in its current scope without asking; with a fixed `user` or `global` that
   differs from the old one, users end up with two copies.
4. **Update your files** in `[Files]`, then build.
5. **Test the update**, not only a fresh install (see
   [Testing an update](#testing-an-update)).
6. **Sign it** if you sign your releases (**Build > Code Signing**, or
   `SetupBuilderCmd /SIGN=`; this also signs the uninstaller inside), and
   publish it.

### Set `AppId` before your first release

`AppId` defaults to `AppName`. If you leave it out and rename the app later,
the new name is a new `AppId`, and the renamed version installs next to the
old one instead of replacing it. Set it explicitly from the first version,
for example `AppId=MyCompany.MyApp`, and never change it. `AppName`,
`AppPublisher` and the other texts can then change freely.

## What an update does

Setup installs over the old version in place; it does not uninstall it first.

- **Install folder:** the one the old version was installed to, whatever
  `DefaultDirName` says now. Changing `DefaultDirName` only affects new
  installations. An update cannot move the app: a different folder on the
  folder page or in `/DIR=` is refused (a silent update exits with `1`),
  because the old folder and its uninstaller would be left behind. To move
  the app, uninstall it first.
- **Components:** the ones installed before are preselected (and kept by a
  silent update unless `/COMPONENTS=` is given). A component added in this
  version is selected unless it is `unchecked`. A component the user clears is
  removed.
- **Replaced files:** every file the new version installs is written, whether
  it changed or not. There is no file-version check. A file with the
  `onlyifdoesntexist` flag is not replaced, which is what you want for a
  default settings file in `{app}` that the user may have edited.
- **Removed files:** files in the install folder that the old version
  installed but the new one no longer does are deleted, and so are shortcuts
  the project no longer has and folders that become empty. You don't need to
  list them anywhere. Files the old version installed outside the install
  folder (in `{appdata}`, say) stay until the app is uninstalled.
- **Files the user or the app created** in the install folder are never
  touched; setup only removes what it installed itself. Files a web UI page
  wrote (`writeTextFile`) are also never treated as obsolete.
- **Registry entries, associations and `PATH`:** written again from the new
  project. Entries the old version wrote and the new one no longer has stay
  until the app is uninstalled; those of a component the user clears are
  undone right away.
- **Rollback:** each existing file is moved to a hidden backup folder before
  it is replaced. If the update fails or is cancelled, everything is put back,
  so the old version keeps working.
- **Uninstaller:** `uninstall.exe` and `uninstall.dat` are replaced, so
  uninstalling later removes exactly what the new version installed.

## The app must not be running

Setup cannot replace files that are in use.

- If the user runs the new setup by hand: before changing anything, setup
  lists the programs that have files of the installation open. The user can
  let setup ask them to close (as Windows does when shutting down; the app may
  ask to save work), close them and click Retry, continue anyway, or cancel.
  A file that is still in use later gets Retry/Cancel.
- If your app starts the update itself, pass `/WAITPID=<its process ID>` and
  exit. Setup waits up to 60 seconds for that process to end before it
  starts writing.
- A silent update fails on the first file in use and rolls back, unless it
  gets `/CLOSEAPPS`: then setup asks the programs to close first.
- `[UninstallRun]` is for uninstalling only; it does not run on updates.

## Updating from inside the app

For a Tauri app and its updater plugin, see [tauri.md](tauri.md).

SetupBuilder has no update checker; your app decides when to update, for
example by comparing its version with one on your server.

1. Download the new setup to `%TEMP%` and verify it: a SHA-256 published on
   your server, or its Authenticode signature.
2. Start it with `/S /UPDATE /WAITPID=<the app's process ID>` and exit the
   app.
   - `/S` installs without any UI. To show the progress, use `/P` and a web UI
     with `CustomUISilent=yes` ([webui.md](webui.md#silent-installs)).
   - `/UPDATE` only updates: if the app is no longer installed (the user
     uninstalled it in the meantime), setup installs nothing and exits with
     code `3`.
   - Add `/LOG="%TEMP%\myapp-update.log"` to find out later why an update
     failed.
3. Restart the new version: a `[Run]` entry with `postinstall` (without
   `skipifsilent` or `unchecked`) runs after a silent update too. Add
   `/NORUN` to the command line if the app should not be started.

```cpp
std::wstring cmd = L"\"" + setup + L"\" /S /UPDATE /WAITPID=" + std::to_wstring(GetCurrentProcessId());
STARTUPINFOW si = {sizeof(si)};
PROCESS_INFORMATION pi;
if (CreateProcessW(setup.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    ExitProcess(0);
}
```

```ini
[Run]
Filename: "{app}\MyApp.exe"; Description: "&Launch MyApp"; Flags: postinstall nowait
```

Per-user installations (`InstallScope=user`) update without any prompt.
All-users installations need administrator rights, so the UAC prompt appears
even with `/S`.

Exit codes: `0` updated, `1` failed (the old version was restored), `2`
cancelled, `3` not installed (only with `/UPDATE`), `4` a newer version is
already installed.

## Where to keep settings and user data

Anything your app writes at run time is safer outside the install folder:

- `{localappdata}\MyApp` or `{appdata}\MyApp` for per-user settings and data.
- `{autoappdata}\MyApp` for data shared by all users of an all-users
  installation.

An all-users installation in Program Files cannot be written to by the app
at all. Setup never deletes these folders on update. They are not removed on
uninstall either, unless you remove them yourself, for example from a web
uninstaller page (see the example in `example\uninstallui`).

If the app does keep a settings file in `{app}`, install the default with
`Flags: onlyifdoesntexist` so updates don't overwrite the user's changes.
Uninstalling deletes it, unless you add `uninsneveruninstall`.

## Changing the project between versions

| Change | Effect on users who update |
|---|---|
| Add or remove files in `{app}` | Added files are installed, removed ones deleted |
| Rename a file in `{app}` | The old name is deleted, the new one installed |
| Remove a file outside `{app}` | It stays until uninstall |
| Remove a `[Registry]` entry | The old value stays until uninstall |
| Add a component | Selected on update unless `unchecked` |
| Remove a component from the project | Its files in `{app}` are deleted like any other removed file |
| Change `DefaultDirName` | None; the app stays in its old folder |
| Change `AppName`, `AppPublisher` | New texts in Settings > Apps (shortcut names come from `[Shortcuts]`) |
| Change `AppId` | A second installation (avoid) |
| Change `InstallScope` between `user` and `global` | A second installation (avoid) |
| Change `Compression` | None; it only affects the installer |
| Add or change a web UI | None for the installed app |

## Testing an update

1. Give a test copy of your project its own `AppId` and `AppName` (for
   example `MyAppTest`), so the test never touches a real installation.
2. Build the **previous** version with it and install it, ideally silently
   into a scratch folder:
   `MyAppTestSetup-old.exe /S /DIR="C:\Temp\myapp-test" /LOG="C:\Temp\old.log"`.
3. Build the **new** version with the same test `AppId` and run it the way
   your users will: by hand, or with `/S /UPDATE /WAITPID=...` from the app.
   Pass `/LOG=` and check the log for "Removed obsolete file" lines and errors.
4. Check the result: the new files are there, removed files are gone, your
   settings survived, and Settings > Apps shows the new version.
5. Uninstall with `uninstall.exe /S` and check that nothing is left behind.

[automation.md](automation.md) describes running and checking installers from
scripts in more detail.
