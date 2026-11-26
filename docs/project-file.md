# Project file reference (`.setup`)

A project is a UTF-8 (or UTF-16) text file divided into sections.

- Lines starting with `;` or `//` are comments.
- Relative paths are relative to the project file.
- `[Setup]` uses `Name=Value` lines.
- Every other section has one entry per line, written as
  `Name: value; Name: "quoted value"`. Inside quotes, write `""` for a literal
  quote character.

```ini
[Setup]
AppName=My App

[Files]
Source: "bin\*"; DestDir: "{app}"; Flags: recursesubdirs

[Run]
Filename: "{app}\MyApp.exe"; Parameters: "--path ""{app}\data"""; Flags: postinstall nowait
```

Errors are reported with their line number, for example
`Line 12: unknown flag "bogus"`.

## `[Setup]`

| Directive | Default | Description |
|---|---|---|
| `AppName` | **required** | Product name shown in the wizard, window titles, shortcuts and Settings > Apps |
| `AppVersion` | `1.0` | Version text. Up to four numeric parts also form the installer's file version |
| `AppPublisher` | | Publisher (version info, Settings > Apps) |
| `AppCopyright` | | Copyright (version info) |
| `AppURL` | | Support link shown in Settings > Apps |
| `AppId` | `AppName` | Name of the Settings > Apps registry key. **Keep it identical across versions** so upgrades replace the existing entry and reuse the previous install folder. Must not contain `\` or `/` |
| `DefaultDirName` | `{userpf}\<AppName>`, or `{pf}\<AppName>` for admin installs | Suggested install folder ([constants](#constants) allowed) |
| `PrivilegesRequired` | `lowest` | `lowest`: per-user install, no UAC prompt. `admin`: requires elevation; shortcuts and the Settings > Apps entry go to all users (HKLM) |
| `OutputFile` | `Output\<AppName>Setup.exe` | Where the installer is written |
| `LicenseFile` | | `.txt` (UTF-8/UTF-16/ANSI) or `.rtf` shown on a License Agreement page the user must accept |
| `InfoBeforeFile` | | `.txt` or `.rtf` shown on an Information page |
| `SetupIcon` | Windows "software installer" icon | `.ico` file for the installer, the uninstaller and the wizard |
| `WizardColor` | `#005AB4` | Color of the wizard's side panel, as `#RRGGBB`. Also passed to web UIs |
| `Compression` | `lzms` | `lzms` (best), `xpress_huff`, `xpress` (fastest), `mszip`, `none`. Chunks that do not shrink are stored |
| `DiskSliceSize` | empty: automatic | Size in MB (1-4095) of external data files. When empty, data stays in the `.exe` unless that would exceed Windows' 4 GiB executable limit; it is then split into 2 GiB slices |
| `AllowChangeDir` | `yes` | Show the install location page |
| `Uninstaller` | `yes` | Create `uninstall.exe` and `uninstall.dat` in the install folder |
| `CreateUninstallRegKey` | `yes` | Register in Settings > Apps (needs `Uninstaller=yes`). This is the only registry write setup makes |
| `UseCustomUI` | `yes` | `no` turns the web UI off: `CustomUI` and `UninstallCustomUI` are ignored, and both programs are built with the classic UI only, without WebView2 |
| `CustomUI` | | Folder containing `index.html`: a custom installer UI ([WEBUI.md](../WEBUI.md)) |
| `CustomUISize` | `640x460` | Web UI window size (client area at 100% scaling) |
| `UninstallCustomUI` | | Folder containing `index.html`: a custom uninstaller UI |
| `UninstallCustomUISize` | `CustomUISize` | Uninstaller window size |
| `CustomUIFallback` | `yes` | `yes`: use the classic UI when WebView2 is unavailable. `no`: tell the user WebView2 is required and offer to download it |

Boolean values accept `yes`/`no`, `true`/`false` or `1`/`0`.

## `[Files]`

| Parameter | Description |
|---|---|
| `Source` | **Required.** A file, or a wildcard in the file-name part (`bin\*.dll`, `assets\*`). A folder must be written as `folder\*` |
| `DestDir` | Default `{app}`. Must be `{app}` or a folder inside it (`{app}\data`) |
| `Flags` | `recursesubdirs`: also include matching files in subfolders, preserving the folder structure |

If two entries install to the same destination, the later one wins. Files
keep their modification times. Empty folders are not created.

## `[Shortcuts]`

| Parameter | Description |
|---|---|
| `Name` | **Required.** Shortcut name. May include a subfolder: `My App\My App` creates a Start Menu folder |
| `Location` | **Required.** `startmenu`, `desktop` or `startup`. All-users locations are used for admin installs |
| `Target` | **Required** (alias `Filename`). What the shortcut opens, usually `{app}\MyApp.exe` |
| `Parameters` | Command-line arguments |
| `WorkingDir` | Default: the target's folder |
| `IconFilename` | Icon file. Default: the target's icon |
| `Description` | Checkbox text for optional shortcuts (default: "Create a desktop shortcut" and similar) |
| `Flags` | `optional`: shown as a checkbox on the Additional Tasks page. `unchecked`: that checkbox starts unchecked (requires `optional`) |

Shortcuts are listed in `uninstall.dat` and removed on uninstall.

## `[Run]`

| Parameter | Description |
|---|---|
| `Filename` | **Required.** Program, document or URL (opened with its default handler) |
| `Parameters` | Command-line arguments |
| `WorkingDir` | Default: the program's folder |
| `Description` | Status text while it runs, or the checkbox text for `postinstall` entries |
| `Flags` | See below |

Without `postinstall`, an entry runs **during installation** after the files,
shortcuts and uninstaller are in place, and setup waits for it to finish.
Once these entries start, the installation can no longer be cancelled or
rolled back. A program that cannot be started is reported as a warning.

With `postinstall`, the entry becomes a **checkbox on the Finish page** and
runs when the user clicks Finish.

| Flag | Applies to | Meaning |
|---|---|---|
| `postinstall` | | Finish-page checkbox instead of running during installation |
| `unchecked` | postinstall | The checkbox starts unchecked |
| `skipifsilent` | postinstall | Do not run in silent mode (by default silent installs run checked entries) |
| `runascurrentuser` | postinstall | Keep administrator rights. By default, elevated setups start post-install programs as the original (non-elevated) user |
| `nowait` | during install | Do not wait for the program to finish |
| `runasoriginaluser` | during install + `nowait` | Start it without administrator rights |
| `hidewindow` | both | Start the program hidden |

`/NORUN` on the installer's command line skips all `postinstall` entries.

## `[UninstallRun]`

Same parameters as `[Run]`, with flags `nowait` and `hidewindow`. These
entries run **before** files are removed, for example to stop a service or
close the app:

```ini
[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/im MyApp.exe /f"; Flags: hidewindow
```

## Constants

Available in `DefaultDirName`, `[Shortcuts]`, `[Run]`, `[UninstallRun]` and
the web UI's `setup.expand` / `setup.exec`:

| Constant | Value |
|---|---|
| `{app}` | The install folder |
| `{src}` | Folder containing the installer |
| `{tmp}` | The user's temporary folder |
| `{win}`, `{sys}` | `C:\Windows`, `C:\Windows\System32` |
| `{pf}`, `{pf32}` | `C:\Program Files`, `C:\Program Files (x86)` |
| `{userpf}` | `%LOCALAPPDATA%\Programs` (per-user programs) |
| `{localappdata}`, `{appdata}` | `%LOCALAPPDATA%`, `%APPDATA%` |
| `{commonappdata}` | `C:\ProgramData` |
| `{desktop}`, `{commondesktop}` | User / public desktop |
| `{programs}`, `{commonprograms}` | User / all-users Start Menu programs |
| `{startup}`, `{commonstartup}` | User / all-users Startup folder |
| `{userdocs}` | Documents |
| `{{` | A literal `{` |

## Complete example

See [`example/Counter.setup`](../example/Counter.setup) (classic wizard,
annotated) and [`example/CounterWeb.setup`](../example/CounterWeb.setup)
(web UI installer and uninstaller), and SetupBuilder's own installer in
[`dist/SetupBuilder.setup`](../dist/SetupBuilder.setup).
