# Custom web UI for SetupBuilder installers

An installer can show your own HTML/CSS/JavaScript instead of the classic
wizard. Setup hosts the page in **Microsoft Edge WebView2** and exposes a
`window.setup` object with the same information and actions the classic
wizard uses. All install logic is unchanged: extraction, shortcuts, the
Settings > Apps entry, rollback and the uninstaller.

For a Tauri app, see [tauri.md](tauri.md): a complete page that also runs for the
app's own updates.

## Enabling it

In the project file (or the **Web UI** tab in SetupBuilder):

```ini
[Setup]
CustomUI=webui                  ; installer page: folder containing index.html (+ css/js/images/fonts)
CustomUISize=760x500            ; window client size at 100% scaling (default 640x460)
UninstallCustomUI=uninstallui   ; uninstaller page (packed into uninstall.exe)
UninstallCustomUISize=640x440   ; default: same as CustomUISize
CustomUIFallback=yes            ; yes: use the classic UI if WebView2 is unavailable
                                ; no:  require WebView2 (setup offers to download it)
```

* With no `CustomUI`, setup always uses the classic wizard. With no
  `UninstallCustomUI`, the uninstaller uses the classic message boxes.
  The two are independent: either, both or neither can be set.
* A program without a web UI is built from a runtime that contains no
  WebView2 code, so it is smaller (about 140 KB each).
* `UseCustomUI=no` (the **Use a web UI** checkbox in SetupBuilder) turns both
  web UIs off without clearing the folder settings.
* The build log says which runtime each program got:
  - `Installer web UI: N file(s), … (falls back to the classic UI)`: the page
    was packed, and `CustomUIFallback=yes`. With `no` it says `(WebView2
    required, no fallback)`.
  - `Installer runtime: classic UI only (no WebView2)` or `Uninstaller
    runtime: …`: that program has no web UI, so it was built without WebView2.
    This is expected when only one of `CustomUI` and `UninstallCustomUI` is
    set.
* Every file in the folder is compressed into the installer and served from
  memory at `https://setup.local/`. Use relative URLs (`style.css`,
  `img/logo.png`). External links open in the user's browser.
* Keep scripts in the folder. A script the page loads from another site (a
  CDN, say) runs with the same `window.setup` access as your own, including
  `exec` and `deletePath`, so whoever controls that site controls the setup.
  Messages to setup are accepted only from `https://setup.local/`.
* `window.setup` exists only in the top-level page, not in frames, and frames
  can only show pages from the folder (or `about:blank`).
* Silent installs (`/S`, `/P`) never show any UI, unless the page is allowed to
  run in them: see [Silent installs](#silent-installs).
* WebView2 asks for `favicon.ico`, so `/LOG` shows `Web UI: file not found:
  favicon.ico` unless the folder has one. That line is harmless. To avoid it,
  add `<link rel="icon" href="data:,">` to the page.
* Command-line switches for testing: `/WEBDEVTOOLS` enables F12 developer
  tools and the right-click menu; `/NATIVEUI` forces the classic wizard
  (only when the fallback is allowed); `/LOG="file"` also records page
  errors, `setup.log()` lines and every file served.

The window appears after `index.html` has loaded (so there is no white flash).
If WebView2 is missing, or the page does not load within 20 seconds, setup
falls back to the classic wizard, or shows an error if the fallback is disabled.

## `setup.info` (available immediately)

| Property | Description |
|---|---|
| `apiVersion` | `4` (2.8.0 and later). `3` (2.7.2) has no silent pages, `show`, `switchScope` or `asUser`; `2` also lacks `installed` and `canRetry` |
| `mode` | `"install"` or `"uninstall"` |
| `appName`, `appVersion`, `publisher`, `url` | From the project |
| `installDir` | Suggested folder: `/DIR=`, else the previous installation's folder, else `defaultDir` |
| `defaultDir` | `DefaultDirName` with constants expanded |
| `installed` | The existing installation, from its Settings > Apps entry: `{ dir, version, relation }`, or `null` when the app is not installed (and always in the uninstaller). `version` is the installed `AppVersion` (`null` if unknown); `relation` is `"upgrade"`, `"same"` or `"downgrade"` for this setup's version compared with it (leading numbers only, so `2.1 beta` counts as `2.1`), or `null` if either version has no numbers. Use it to label the button "Update", "Reinstall" or "Install older version" |
| `allowChangeDir` | `false` if the user may not choose a folder |
| `requiredBytes`, `requiredText` | Disk space needed, e.g. `"118 KB"` |
| `license`, `info` | `null` or `{ format: "text" \| "rtf", text, rtf? }`. `text` is always plain text; `rtf` holds the original RTF |
| `tasks` | Optional shortcuts: `[{ id, text, location, checked }]` |
| `shortcuts` | All shortcuts: `[{ id, name, location, optional }]` |
| `postInstall` | Finish-page programs: `[{ id, text, checked, components }]` (empty with `/NORUN`). Their `Check:` is evaluated after installing, so the files exist and `{app}` is the chosen folder: when the `done` event arrives, entries whose components were not installed or whose `Check:` is false have been removed from this array |
| `shared` | Files installed as hard links (`HardLinks=yes`): `[{ size, members }]`. `members` has one component list per copy (`[]` = always installed). The files take `size` bytes once, however many copies are installed, so a selection that installs `n` of the copies needs `(n - 1) * size` bytes less than the component sizes add up to |
| `sharedSavings` | Those savings, in bytes, for the `checked` selection. `requiredBytes` already subtracts them |
| `components` | `[{ name, text, checked, installed, fixed, size, sizeText }]`, from `[Components]`. `checked` is the remembered selection on an update, else the default (so a component added since the last install is checked unless it is `unchecked`). `installed` is true when the existing installation has it. `fixed` ones cannot be cleared. `requiredBytes` assumes the `checked` ones |
| `admin`, `elevated` | All-users install / running elevated |
| `scope` | `"global"` (all users) or `"user"`. With `InstallScope=preferuser` or `preferglobal`, setup asks before the page opens |
| `canSwitchScope`, `preferredScope` | Whether the page should ask who to install for, and the choice to start with (`"user"` or `"global"`, from `InstallScope`). See [below](#asking-who-to-install-for) |
| `unattended` | `null`, or `"silent"` (`/S`) or `"passive"` (`/P`) when the page was started without a window. See [below](#silent-installs) |
| `update` | `true` with `/UPDATE` |
| `state` | What the page passed to `switchScope()`, in the copy with administrator rights; else `null` |
| `uninstaller`, `appsList` | Whether uninstall.exe and the Settings > Apps entry are created |
| `wizardColor` | `"#RRGGBB"` from `WizardColor` |

## Methods (all return Promises)

| Call | Result |
|---|---|
| `setup.validateDir(path)` | `{ ok, dir, error, existsNonEmpty, freeBytes, freeText, requiredBytes }`. `dir` is the normalised path; `existsNonEmpty` means the folder already has files (ask before using it) |
| `setup.browseForFolder(currentPath)` | Chosen folder (with the product folder name appended) or `null` |
| `setup.install({ dir, tasks, components })` | Starts installing. `tasks` is an array of task ids to perform, `components` an array of component names to install; the `fixed` components are always added (omit either for the defaults). Resolves `{ ok: true, dir }` or `{ ok: false, error }`, also while installing or after it finished. If the user cancels in the files-in-use dialog, the `done` event has `canRetry: true` and `install()` may be called again |
| `setup.cancel()` | During installation: requests cancellation and rollback. Resolves `{ cancelling }` (`false` once past the point of no return) |
| `setup.finish({ run })` | After installation: runs the post-install programs whose ids are in `run` (omit for the defaults), then closes setup |
| `setup.close({ exitCode })` | Closes setup (rejects while installing; call `cancel()` first). `exitCode` is optional: by default 0 after a successful installation, 1 after a failed one, else 2 |
| `setup.show()` | Shows the window of a page that runs in a silent install. `true` if it is visible, `false` where nobody could see it (a service, remote management) |
| `setup.switchScope('global', state)` | Installs for all users: asks for administrator rights and continues in a new window. See [below](#asking-who-to-install-for) |
| `setup.uninstall()` | Uninstaller only: runs `[UninstallRun]`, removes the installed files, shortcuts, folders and the Settings > Apps entry. Progress events follow; resolves `{ ok: true }` once started, or `{ ok: false, error }` (for example while it is already running) |
| `setup.openUrl(url)` | Opens an `http(s):` or `mailto:` link in the default browser |
| `setup.log(message)` | Writes a line to the `/LOG` file |
| `setup.on(event, fn)` | Subscribes to an event; returns an unsubscribe function |

### Running commands and handling files

These work in both the installer and the uninstaller. Constants such as
`{app}`, `{sys}`, `{appdata}` are expanded in every path and argument.

| Call | Result |
|---|---|
| `setup.exec(options)` | Runs a program (see below). Resolves `{ ok, exitCode, output, timedOut }` or `{ ok: false, error }` |
| `setup.expand(text)` | `text` with constants expanded, e.g. `await setup.expand('{appdata}\\MyApp')` |
| `setup.pathExists(path)` | `{ exists, isDir, path }` |
| `setup.deletePath(path, { recursive })` | Deletes a file, an empty folder, or a whole folder with `recursive: true`. Resolves `{ ok, existed, path, error? }`. Rejects relative paths, drive roots and well-known folders (Windows, Program Files, the user profile, AppData, Documents, Desktop, Start Menu, Temp, ...) |

### Configuring the installed app

To configure the app with what the user chose on the page, use these calls.
For example, write a settings file or a registry value once installation has
finished. Paths may start with constants (`{app}`, `{appdata}`, ...).

| Call | Result |
|---|---|
| `setup.readTextFile(path)` | `{ ok, exists, text, path, error? }`. Reads UTF-8, UTF-16 (with BOM) or ANSI text; `text` is `null` when the file does not exist. Works at any time, also in the uninstaller |
| `setup.writeTextFile(path, text, { append, encoding, uninstall })` | Writes `text`, creating the folders it needs. `encoding`: `"utf8"` (default, no BOM), `"utf8bom"` or `"utf16"`. `append: true` adds to the end. Resolves `{ ok, existed, path, error? }` |
| `setup.getRegistryValue({ root, key, name })` | `{ ok, exists, type, data, error? }`. `type` is `"string"`, `"expandstring"`, `"dword"`, `"qword"`, `"multistring"` (`data` is an array) or `"other"`. Works at any time |
| `setup.setRegistryValue({ root, key, name, type, data, uninstall })` | Creates the key if needed and sets the value. `type` as above (default `"string"`); numbers for `dword`/`qword` may be given as numbers or strings (`"0x10"`). Resolves `{ ok, existed, error? }` |

- **Registry root:** `root` is `"HKCU"`, `"HKLM"` (all-users installations only) or
  `"HKA"`, which is HKLM when installing for all users and HKCU otherwise. An
  empty `name` is the key's default value. Keys are opened in the 64-bit view.
- **When writing works:** `writeTextFile` and `setRegistryValue` work after a
  successful installation (in the `done` event, or later on the finish page),
  and not in the uninstaller. Collect the settings on earlier pages and write them
  then. This is after the point of no return, so these changes are not part of
  the rollback: if a write fails, the installation stays as it is, and the
  page decides what to tell the user.
- **Uninstall:** by default (`uninstall: true`) the uninstaller removes what the
  call created: a file that did not exist before (and folders it needed), or
  a registry value that did not exist before (and keys left empty). Something
  that already existed is changed but left in place. Use `uninstall: false` for
  data that should stay. An update never deletes a file the page wrote, even if
  it does not write it again.

```js
setup.on('done', async (r) => {
  if (!r.success) return;
  await setup.writeTextFile('{app}\\settings.json', JSON.stringify({ server, theme }, null, 2));
  await setup.setRegistryValue({ root: 'HKA', key: 'Software\\MyApp', name: 'Language', data: lang });
});
```

`setup.exec` options:

| Option | Default | Meaning |
|---|---|---|
| `file` | (required) | Program, document or URL. `setup.exec('notepad.exe')` is shorthand for `{ file }`. A name without a folder is looked up only in System32, the Windows folder and the folders in PATH, never next to the setup; use a full path (`{app}\\tool.exe`) for anything else |
| `args` | `""` | Command-line arguments |
| `cwd` | program's folder | Working directory |
| `wait` | `true` | Wait for the program to exit and report `exitCode` |
| `hidden` | `true` | Hide the program's window (console tools run without a console) |
| `capture` | `false` | Capture stdout + stderr into `output` (implies waiting; up to 4 MB) |
| `timeout` | none | Milliseconds to wait; with `capture` the program is terminated when it expires (`timedOut: true`) |
| `elevate` | `false` | Run as administrator (UAC prompt unless setup is already elevated); cannot be combined with `capture` |
| `asUser` | `false` | In a setup with administrator rights, run the program without them, as the signed-in user; it fails rather than run with them. Use it for programs in folders users can change. Cannot be combined with `elevate` or `capture` |

Commands run on a background thread, so the page stays responsive. For example:

```js
// Is the app running? Close it before uninstalling.
const r = await setup.exec({ file: '{sys}\\tasklist.exe', args: '/fi "imagename eq MyApp.exe" /fo csv /nh', capture: true });
if (r.output.includes('"MyApp.exe"')) await setup.exec({ file: '{sys}\\taskkill.exe', args: '/im MyApp.exe /f' });

// Optionally remove user data that is not part of the installation.
if (removeData) await setup.deletePath('{appdata}\\MyApp', { recursive: true });
await setup.uninstall();
```

## The uninstaller page

`uninstall.exe` (also started from Settings > Apps > Uninstall) shows the
`UninstallCustomUI` page instead of the classic "Are you sure?" message box.
The page confirms with the user, may run any preparation through `exec` /
`deletePath`, then calls `setup.uninstall()` and shows the result:

* `setup.info` has `mode: "uninstall"` and `installDir` (the folder being removed).
* Events: `progress`, `status`, `file`, then `done` with
  `{ success, cancelled, error, failed: [paths that could not be deleted] }`.
* If programs are using the app's files, `uninstall()` first shows a native
  dialog that lists them, over the page. If the user cancels there, nothing
  has been changed (not even `[UninstallRun]` has run): `done` comes with
  `cancelled: true` and `canRetry: true`, and the page may call `uninstall()` again (the example
  goes back to its confirm step). A page made for SetupBuilder 2.5 that does
  not check `cancelled` shows its failure page with an empty `error`.
* Anything the page itself removes (user data, say) is best removed after
  `done` with `success: true`, as the example does, so that a cancelled
  uninstall leaves it in place.
* Closing the window before `uninstall()` simply exits; while removal runs it
  cannot be cancelled. `uninstall.exe /S` stays silent and never shows the page.
* `{app}` refers to the installation being removed.

## Silent installs

By default `/S` and `/P` install without the page. With `CustomUISilent=yes` the
page runs in them too, without a window, and takes all the decisions. That
suits pages that do more than install, such as removing the copy that another
installer made.

```js
if (info.unattended) {                          // "silent" (/S) or "passive" (/P)
  if (info.update && !info.installed) return setup.close({ exitCode: 3 });
  if (info.unattended === 'passive') await setup.show();   // show the progress
  setup.on('done', (r) => r.success ? setup.finish() : setup.close({ exitCode: 1 }));
  await setup.install({ dir: info.installDir });
}
```

* Nothing happens by itself: the page must call `install()`, and then
  `finish()` or `close()`.
* A hidden page that does nothing for 2 minutes is closed, because nobody can
  see that it is stuck (after an error in its script, say):
  - Every `setup.*` call starts the 2 minutes again, and so does the end of the
    installation or of a program started with `setup.exec()`. The time while
    those run, or while Windows asks for permission, does not count.
  - Waiting in the page itself does count. If it may wait longer, for a
    `fetch()` or a timer, call `setup.log()` now and then.
  - The exit code is 1, or 0 if the app was installed and only `finish()` is
    missing. The programs in `[Run]` are not started then.
  - After `setup.show()` there is no limit.
* `setup.show()` shows the window, although the user asked for no UI. Do that
  when only a person can go on: a question, or a permission prompt. From then
  on setup also shows its own messages, such as files in use. A script that runs
  `/S` then waits for an answer.
* With `/UPDATE`, setup does not exit with code 3 itself when the app is not
  installed: the page decides (`info.update`, `info.installed`).
* An older version over a newer one is still refused first (exit code 4).
* Timers run slower in a hidden page, and animation frames do not run.
* Without WebView2 setup installs without the page. With `CustomUIFallback=no`
  it says that WebView2 is required, or exits with 1 where nobody could see that.
* The uninstaller's `/S` never runs a page.

## Asking who to install for

With `InstallScope=preferuser` or `preferglobal`, setup normally asks in a
Windows dialog before the page opens. With `CustomUIAsksScope=yes` the page
asks: it starts for the current user, with `info.canSwitchScope` set to `true`.
(It is `false` when there is nothing to ask: the app is installed already, or
`/ALLUSERS` or `/CURRENTUSER` was given.)

```js
if (choice === 'global' && info.scope !== 'global') {
  const r = await setup.switchScope('global', { dir, tasks });
  // Only reached if that failed: { ok: false, declined, error }
  if (r.declined) showChoiceAgain();
}
```

Windows asks for permission. When it is given, this window disappears and setup
starts again with administrator rights. The page there finds `info.scope`
`"global"` and what you passed as `info.state` (JSON, up to 4 KB), so it can go
straight on to `install()`. The first setup waits, and returns its exit code.

* Check `info.state` like any input. It arrives on the command line.
* Use `setup.expand('{pf}\\MyApp')` to show the folder for all users beforehand:
  `{autopf}` is still the user's.
* The page in that window runs in a browser process without administrator
  rights: Edge drops them itself. `setup.*` calls have them.

## Events

| Event | Data |
|---|---|
| `progress` | `{ indeterminate: true }` or `{ indeterminate: false, permille, percent }` |
| `status` | `{ text }`: "Extracting files...", "Creating shortcuts...", ... |
| `file` | `{ text }`: the file currently being written |
| `noreturn` | Programs from `[Run]` are about to run; cancelling is no longer possible |
| `done` | `{ success, cancelled, canRetry, error, warnings: [], postInstall: [], installDir }`. `postInstall` lists the ids of the finish-page programs still offered (see `setup.info.postInstall`). On an update, `install()` first shows a native dialog over the page if programs are using the app's files; choosing Cancel there ends with `cancelled: true` and `canRetry: true` before any file was written, and the page may call `install()` again (go back to the page with the Install button). After a cancel during installation (`canRetry: false`) the changes have been rolled back and the page should offer only to close |
| `closerequest` | The user clicked the window's close button: `{ installing, done }` |

Default behaviour when the page does **not** subscribe:

* `closerequest`: setup shows the classic "Exit Setup?" confirmation.
* `done` with `cancelled: true`: setup closes.

If the page subscribes to `closerequest` but does nothing, a second click on
the close button falls back to the built-in confirmation, so a broken page can
always be closed.

## Minimal page

```html
<!doctype html>
<meta charset="utf-8">
<h1 id="title"></h1>
<p>Installing to <code id="dir"></code></p>
<progress id="bar" max="100" value="0"></progress>
<button id="go">Install</button>
<script>
  const S = window.setup;
  document.getElementById('title').textContent = `Install ${S.info.appName}`;
  document.getElementById('dir').textContent = S.info.installDir;
  S.on('progress', (p) => { if (!p.indeterminate) bar.value = p.percent; });
  S.on('done', (r) => r.success ? S.finish() : alert(r.error));
  go.onclick = async () => {
    const r = await S.install({ dir: S.info.installDir });
    if (!r.ok) alert(r.error);
  };
</script>
```

`example\webui` is a complete wizard (license, folder choice, tasks, summary,
progress, finish options, dark mode) to start from.
