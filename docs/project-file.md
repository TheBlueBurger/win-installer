# Project file reference (`.setup`)

A project is a UTF-8 (or UTF-16) text file divided into sections.

- Lines starting with `;` or `//` are comments. A comment needs a line of its own: after a value, it would be part of the value.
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
| `AppVersion` | `1.0` | Version text. Up to four numeric parts also form the installer's file version. Setup compares them with the installed version (from Settings > Apps) and asks before installing an older version over a newer one; see [updates.md](updates.md) |
| `AppPublisher` | | Publisher (version info, Settings > Apps) |
| `AppCopyright` | | Copyright (version info) |
| `AppURL` | | Support link shown in Settings > Apps |
| `AppId` | `AppName` | Name of the Settings > Apps registry key. **Keep it identical across versions** so upgrades replace the existing entry and reuse the previous install folder (see [updates.md](updates.md)). Must not contain `\` or `/` |
| `DefaultDirName` | `{userpf}\<AppName>` (user), `{pf}\<AppName>` (global), `{autopf}\<AppName>` (prefer…) | Suggested install folder ([constants](#constants) allowed). In the default, characters of `AppName` that a folder name cannot have (`: * ? " < > |`) become `_` |
| `InstallScope` | `user` | Who the app is installed for. See [Install scope](#install-scope) |
| `PrivilegesRequired` | | Older form of `InstallScope`: `lowest` = `user`, `admin` = `global`. Used only when `InstallScope` is not set |
| `MinVersion` | | Lowest Windows version, such as `10.0.19041` (Windows 10 2004) or `10.0.22000` (Windows 11). On older versions setup says so and exits with code 1 |
| `AddToPath` | | Folders to add to `PATH`, separated by `;`, such as `{app}\bin`. Goes into the user's `PATH`, or the system `PATH` for all-users installs. Removed again on uninstall. A folder whose path contains `;` cannot be in `PATH`: setup skips it with a warning |
| `OutputFile` | `Output\<AppName>Setup.exe` | Where the installer is written. A relative path is relative to the project file, like every path in a project. The folder is created if needed |
| `LicenseFile` | | `.txt` (UTF-8/UTF-16/ANSI) or `.rtf` shown on a License Agreement page the user must accept |
| `InfoBeforeFile` | | `.txt` or `.rtf` shown on an Information page |
| `SetupIcon` | Windows "software installer" icon | `.ico` file for the installer, the uninstaller and the wizard |
| `WizardColor` | `#005AB4` | Color of the wizard's side panel, as `#RRGGBB`. Also passed to web UIs |
| `Compression` | `lzms` | `lzms`, `lzma2` (smallest), `xpress_huff`, `xpress` (fastest), `mszip`, `none`. The Windows algorithms compress 64 MiB chunks separately, and chunks that do not shrink are stored. `lzma2` compresses everything as one stream with a large dictionary, so it finds repeats across the archive: for large installers it is usually clearly smaller than `lzms` (about 20% for a 660 MB game collection). Building is slower (about 2 minutes for that collection), and extracting needs about the dictionary size in memory. See [LZMA2 options](#lzma2-options) |
| `Lzma2Level` | `9` | With `Compression=lzma2`: 1 (fastest) to 9 (smallest) |
| `Lzma2Dictionary` | `128` | With `Compression=lzma2`: dictionary size in MB (1-1536). Setup needs about this much memory to extract. For less data it is cut to about the data size |
| `HardLinks` | `no` | Files with identical content are always packed once. With `yes`, the installer also installs the copies as NTFS hard links to one file, so they take disk space once. Copies are made instead for files under 64 KB, files with `onlyifdoesntexist` or `uninsneveruninstall`, files that programs often write to (`.ini`, `.json`, `.xml`, `.txt`, `.sav` and similar), files in different root folders, and when a link is not possible (for example a different drive). Updates replace a linked file without changing the other links |
| `DiskSliceSize` | empty: automatic | Size in MB (1-4095) of external data files. When empty, data stays in the `.exe` unless that would exceed Windows' 4 GiB executable limit; it is then split into 2 GiB slices |
| `AllowChangeDir` | `yes` | Show the install location page |
| `Uninstaller` | `yes` | Create `uninstall.exe` and `uninstall.dat` in the install folder |
| `CreateUninstallRegKey` | `yes` | Register in Settings > Apps (needs `Uninstaller=yes`) |
| `UseCustomUI` | `yes` | `no` turns the web UI off: `CustomUI` and `UninstallCustomUI` are ignored, and both programs are built with the classic UI only, without WebView2 |
| `CustomUI` | | Folder containing `index.html`: a custom installer UI ([webui.md](webui.md)) |
| `CustomUISize` | `640x460` | Web UI window size (client area at 100% scaling) |
| `UninstallCustomUI` | | Folder containing `index.html`: a custom uninstaller UI |
| `UninstallCustomUISize` | `CustomUISize` | Uninstaller window size |
| `CustomUIFallback` | `yes` | `yes`: use the classic UI when WebView2 is unavailable. `no`: tell the user WebView2 is required and offer to download it |
| `CustomUISilent` | `no` | `yes`: the installer page also runs with `/S` and `/P`, hidden, and decides what to do. See [Silent installs](webui.md#silent-installs) |
| `CustomUIAsksScope` | `no` | `yes`: the installer page asks who to install for, instead of a Windows dialog. Needs `InstallScope=preferuser` or `preferglobal`. See [Asking who to install for](webui.md#asking-who-to-install-for) |

Boolean values accept `yes`/`no`, `true`/`false` or `1`/`0`.

### LZMA2 options

```ini
Compression=lzma2
; 1 (fastest) to 9 (smallest)
Lzma2Level=9
; in MB, 1 to 1536
Lzma2Dictionary=128
```

The dictionary decides how far back LZMA2 looks for repeated data, and also
how much memory setup needs while extracting: about the dictionary size, or
less when the data is smaller. A larger dictionary helps when the same data
occurs far apart, as with copies of one game in several versions: 256 MB
packed a 660 MB collection 3% smaller than 128 MB, 64 MB 13% larger.
Building needs about 11 times the dictionary size in memory (1.4 GB for 128 MB).

The level and dictionary can also be set on the **Options** tab in
SetupBuilder.

### Install scope

| `InstallScope` | Behaviour |
|---|---|
| `user` | For the current user only: no UAC prompt. Settings > Apps entry, shortcuts, registry (`HKA`) and `PATH` are the user's |
| `global` | For all users: always asks for administrator rights. Entries go to HKLM, shortcuts to the all-users Start menu |
| `preferuser` | Asks "Who should … be installed for?", with **Only for me** preselected. Choosing all users asks for administrator rights |
| `preferglobal` | The same question with **For all users** preselected. A silent install tries all users first, and falls back to the current user if the UAC prompt is declined |

With `preferuser` and `preferglobal`:

- Setup doesn't ask if the app is already installed. It updates the existing
  installation in its current scope.
- Silent installs use the preselected choice. Override it with `/ALLUSERS` or
  `/CURRENTUSER`.
- `{autopf}` and `{autoappdata}` follow the choice. `DefaultDirName` defaults
  to `{autopf}\<AppName>`.
- With `CustomUIAsksScope=yes`, a web installer page asks instead of the
  Windows dialog ([webui.md](webui.md#asking-who-to-install-for)).
- When all users is chosen, setup restarts itself with administrator rights,
  then waits for that copy and returns its exit code.

The uninstaller asks for administrator rights only when it removes an
all-users installation. A per-user setup or uninstaller started with "Run as
administrator" restarts itself without administrator rights, because a
per-user installation never needs them.

An all-users installation needs a folder that only administrators can change.
Otherwise any user could replace `uninstall.exe` or edit `uninstall.dat`, and
an administrator would later run those with full rights.

- **Program Files** is already protected.
- **Elsewhere** (`C:\Tools\MyApp`, say), setup creates the folder with the
  same protection: only Administrators and SYSTEM can change it, and users can
  read and run its files. An existing empty folder is replaced by a protected
  one.
- **The folders above it** must be just as safe: whoever could rename
  `C:\Tools` could put their own `C:\Tools\MyApp` in its place. Setup creates
  missing ones with the same protection. An existing one that users can
  change is protected too if it holds nothing but the way to the install
  folder, and refused otherwise. So `C:\Tools\MyApp` works when setup creates
  `C:\Tools`, but not inside a folder a user made for other things (`C:\dev`)
  or a user profile.
- **An existing folder with other files** that users can change is refused.
  The folder page says so, and a silent install fails. Choose an empty folder
  or one in Program Files.
- **Network folders and drives without permissions** (FAT32, exFAT) are
  refused for all-users installs.
- **An all-users installation by an older SetupBuilder** in such a folder is
  taken over when it is updated: the folder is moved aside, a new protected
  one is created, and its files are moved in. Program files (`.exe`, `.dll`
  and similar) that the old `uninstall.dat` does not list are left out, as
  someone could have planted them. This needs the app to be closed.

As in Program Files, the app cannot write to its own folder then; keep
settings in `{autoappdata}` or `{localappdata}`.

## `[Components]`

Optional or required parts that the user picks on a **Select Components**
page, such as language packs or extra features:

```ini
[Components]
Name: "main"; Description: "Program files"; Flags: fixed
Name: "lang-de"; Description: "German language pack"
Name: "lang-fr"; Description: "French language pack"; Flags: unchecked
Name: "tools"; Description: "Command-line tools"; Flags: unchecked

[Files]
Source: "app\*"; DestDir: "{app}"; Flags: recursesubdirs
Source: "lang\de\*"; DestDir: "{app}\lang\de"; Components: lang-de
Source: "lang\fr\*"; DestDir: "{app}\lang\fr"; Components: lang-fr
Source: "tools\*"; DestDir: "{app}\tools"; Components: tools
```

| Parameter | Description |
|---|---|
| `Name` | **Required.** Identifier: letters, digits, `_ - .`. Used in `Components:`, `/COMPONENTS=` and `component()` |
| `Description` | Text on the Select Components page |
| `Flags` | `fixed`: always installed, shown as "(required)". `unchecked`: not selected by default |

How components work:

- **Tying entries to components.** `[Files]`, `[Shortcuts]`, `[Run]`,
  `[UninstallRun]`, `[UninstallDelete]`, `[Registry]` and `[Associations]` entries take
  `Components: "a b"`. The entry is included when **any** of the listed
  components is selected. Entries without `Components` are always included.
- **Sizes.** The page shows each component's size. The disk space shown
  counts only the selected components.
- **Updates remember the choice.** The selection is saved in
  `uninstall.dat`. When setup runs over an existing installation, the
  previously installed components start out selected and the others start
  out cleared. Components that are new in this version start at their
  default.
- **Deselecting removes.** A component that is cleared during an update is
  removed: its files (also those outside `{app}`), shortcuts, registry
  entries (`unins…` flags) and associations.
- **Silent installs** use the remembered or default selection.
  `/COMPONENTS="lang-de,tools"` installs exactly those components plus the
  `fixed` ones. An unknown name fails a silent install with exit code 1.
- **`[UninstallRun]`** entries with `Components` run only if that component
  is installed.

## `[Files]`

| Parameter | Description |
|---|---|
| `Source` | **Required.** A file, or a wildcard in the file-name part (`bin\*.dll`, `assets\*`). A folder must be written as `folder\*` |
| `DestDir` | Default `{app}`. A folder inside `{app}`, or one starting with `{appdata}`, `{localappdata}`, `{commonappdata}`, `{autoappdata}`, `{userdocs}`, `{pf}`, `{pf32}`, `{userpf}`, `{autopf}` or `{tmp}` |
| `Flags` | See below |
| `Components` | Install only with these [components](#components) |
| `Check` | Install the file only if this [condition](#conditions-check) is true |

| Flag | Meaning |
|---|---|
| `recursesubdirs` | Also include matching files in subfolders, preserving the folder structure. Links and junctions are not followed; the build warns about each one, and about folders it cannot read |
| `onlyifdoesntexist` | Don't replace an existing file. Use this for settings files the user may have changed. Uninstalling still deletes the file, even one that was there before setup; add `uninsneveruninstall` to keep it |
| `uninsneveruninstall` | Leave the file in place on uninstall, for example user data outside `{app}` |

A default settings file that updates must not replace and uninstalling must
not delete:

```ini
Source: "defaults\settings.ini"; DestDir: "{appdata}\MyApp"; Flags: onlyifdoesntexist uninsneveruninstall
```

If two entries install to the same destination, the later one wins. Files
keep their modification times. Empty folders are not created.

Files outside `{app}` are removed on uninstall like the others, unless they
are flagged `uninsneveruninstall`. Folders that setup created for them are
removed once they are empty. Updates never delete them as obsolete, except
when their [component](#components) is cleared during the update.

`{tmp}` is a private temporary folder that is deleted when setup exits. Use it
for prerequisite installers that a `[Run]` entry starts
(see [Prerequisites](#prerequisites)).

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
| `Components` | Create it only with these [components](#components) |
| `Check` | Create the shortcut only if this [condition](#conditions-check) is true |

Shortcuts are listed in `uninstall.dat` and removed on uninstall.

## `[Run]`

| Parameter | Description |
|---|---|
| `Filename` | **Required.** Program, document or URL (opened with its default handler) |
| `Parameters` | Command-line arguments |
| `WorkingDir` | Default: the program's folder |
| `Description` | Status text while it runs, or the checkbox text for `postinstall` entries |
| `Flags` | See below |
| `Components` | Run it only with these [components](#components) |
| `Check` | Run the entry only if this [condition](#conditions-check) is true. For `postinstall` entries it also decides whether the checkbox is shown; it is evaluated after the files are installed, so `fileexists({app}\x.exe)` works |

Without `postinstall`, an entry runs **during installation** after the files,
shortcuts and uninstaller are in place, and setup waits for it to finish.
Once these entries start, the installation can no longer be cancelled or
rolled back. A program that cannot be started is reported as a warning.

With `postinstall`, the entry becomes a **checkbox on the Finish page** and
runs when the user clicks Finish.

| Flag | Applies to | Meaning |
|---|---|---|
| `postinstall` | | Finish-page checkbox instead of running during installation |
| `unchecked` | postinstall | The checkbox starts unchecked. A silent install does not run the entry either |
| `skipifsilent` | postinstall | Do not run in silent mode. Without it, a silent install runs every entry that is not `unchecked` |
| `runascurrentuser` | postinstall | Keep administrator rights. By default, elevated setups start post-install programs as the original (non-elevated) user, and do not start them at all if that is not possible |
| `nowait` | during install | Do not wait for the program to finish |
| `runasoriginaluser` | during install + `nowait` | Start it without administrator rights. Without `nowait` it has no effect: an all-users setup then runs the program with administrator rights, and the build warns about it |
| `hidewindow` | both | Start the program hidden |

`/NORUN` on the installer's command line skips all `postinstall` entries.

## `[UninstallRun]`

Same parameters as `[Run]` (including `Check`), with flags `nowait` and
`hidewindow`. These entries run **before** files are removed, for example to
stop a service or close the app:

```ini
[UninstallRun]
Filename: "{sys}\taskkill.exe"; Parameters: "/im MyApp.exe /f"; Flags: hidewindow
```

Programs that merely have the app's files open don't need an entry here:
the uninstaller lists them and offers to close them.

## `[UninstallDelete]`

Files and folders the app creates itself, such as logs, caches or a
downloaded update, that the uninstaller should remove too. Files that setup
installed are always removed and don't belong here.

```ini
[UninstallDelete]
Type: filesandordirs; Name: "{app}\logs"
Type: filesandordirs; Name: "{localappdata}\MyApp\cache"
Type: files; Name: "{app}\temp\*.tmp"
Type: dirifempty; Name: "{localappdata}\MyApp"
```

| Parameter | Description |
|---|---|
| `Type` | **Required.** `files`: the matching files. `filesandordirs`: the matching files and folders, with everything in them. `dirifempty`: the folder, only if it is empty |
| `Name` | **Required.** A path starting with `{app}`, `{localappdata}`, `{appdata}`, `{commonappdata}`, `{autoappdata}` or `{userdocs}`. Wildcards (`*`, `?`) are allowed in the last part, not with `dirifempty` |
| `Components` | Only if one of these [components](#components) was installed |
| `Check` | Only if this [condition](#conditions-check) is true when uninstalling |

The entries run in order, after the installed files are removed and before
the install folder is. So a `dirifempty` for the app's data folder belongs
after the entries that empty it.

To keep a mistake from deleting someone's whole profile, or the whole folder
a user installed into (`{app}` can be any folder, such as `D:\`), `Name` must
first name a folder or file below the constant, without wildcards:
`{localappdata}\MyApp\*` and `{app}\logs\*` are allowed, `{localappdata}\*`,
`{app}\*` and `{localappdata}` are not. `..` and parts ending in a dot or a
space are never allowed. If any folder on the way is a link or junction, the
entry is skipped; links inside a deleted folder are removed without touching
what they point to.

An all-users uninstall runs as an administrator, so `{localappdata}`,
`{appdata}` and `{userdocs}` would be that administrator's folders (or the
system account's), not the app user's. It skips those entries; the builder
warns about them when the project can install for all users. Use
`{autoappdata}` or `{commonappdata}` for data an all-users app shares. Settings and user data are
usually better left in place, or removed only when the user asks for it
(for example from a [web uninstaller page](webui.md)).

## `[Registry]`

```ini
[Registry]
Root: HKA; Subkey: "Software\My Company\My App"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\My Company\My App"; ValueType: string; ValueName: "InstallDir"; ValueData: "{app}"
Root: HKCU; Subkey: "Software\My Company\My App"; ValueType: dword; ValueName: "Theme"; ValueData: "1"; Flags: createvalueifdoesntexist
```

| Parameter | Description |
|---|---|
| `Root` | **Required.** `HKCU`, `HKLM` (needs an all-users install) or `HKA`: HKLM for all-users installs, HKCU otherwise |
| `Subkey` | **Required.** The key, created if missing ([constants](#constants) allowed) |
| `ValueType` | `string`, `expandsz`, `multisz` (separate strings with `{break}`), `dword`, `qword` (decimal or `0x` hex) or `none` (only create the key). Default: `string`, or `none` without a name or data |
| `ValueName` | Value name. Empty = the key's default value |
| `ValueData` | The data ([constants](#constants) allowed) |
| `Flags` | `uninsdeletekey`: delete the whole key on uninstall. `uninsdeletekeyifempty`: delete it if it is empty then. `uninsdeletevalue`: delete the value. `createvalueifdoesntexist`: don't replace an existing value |
| `Components` | Write it only with these [components](#components) |
| `Check` | Write it only if this [condition](#conditions-check) is true |

An entry without `ValueName` and `ValueData` only creates the key. Use one, as
in the first line above, to give a key its own uninstall flag: for example
`uninsdeletevalue` on each value plus a key-only entry with
`uninsdeletekeyifempty`, so the key goes too unless something else has put
values in it.

`uninsdeletekey` is for a key that only your app uses. On keys that Windows
or many programs share, such as `Software`, `Software\Microsoft`,
`Software\Classes` or `Software\Microsoft\Windows\CurrentVersion\Run`, the
builder warns, and the uninstaller deletes only the value the entry wrote. It
cannot know about a key that several of your own apps share
(`Software\My Company`): use `uninsdeletekeyifempty` there.

Registry entries are written after the files, once the installation can no
longer be rolled back. Without an `unins…` flag, they stay after uninstall.
Updates write them again.

## `[Associations]`

File types and URL protocols that open with the app:

```ini
[Associations]
Extension: ".mydoc"; Description: "My App document"; Target: "{app}\MyApp.exe"
Protocol: "myapp"; Description: "My App link"; Target: "{app}\MyApp.exe"; Parameters: "--open ""%1"""
```

| Parameter | Description |
|---|---|
| `Extension` or `Protocol` | **One is required.** A file extension (`.mydoc`), or a URL scheme (`myapp` for `myapp://…` links) |
| `Target` | **Required.** The program that opens it |
| `Parameters` | Default `"%1"` (the file or the link) |
| `Description` | Shown in Explorer and the "Open with" list. Default: "\<AppName\> file", or the AppName for protocols |
| `ProgId` | Extensions only. Default `<AppId>.<ext>`, such as `MyApp.mydoc` |
| `IconFilename` | Icon, as `file,index`. Default: the target's first icon |
| `Components` | Register it only with these [components](#components) |
| `Check` | Register it only if this [condition](#conditions-check) is true |

Associations go under `Software\Classes` in HKCU, or in HKLM for all-users
installs. Details:

- **Extensions:** the app is listed in "Open with" for that extension. It
  becomes the default program only if the extension has none yet. Windows
  then lets the user choose; apps cannot take over a type that already has a
  default.
- **Protocols:** registered directly.
- **Uninstall:** removes them, unless another program has replaced the
  registration in the meantime.

## Prerequisites

A prerequisite installer (VC++ runtime, .NET, …) goes to `{tmp}`, and a
`[Run]` entry starts it when it is needed:

```ini
[Files]
Source: "redist\vc_redist.x64.exe"; DestDir: "{tmp}"; Check: "not regdwordatleast(HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64, Installed, 1)"

[Run]
Filename: "{tmp}\vc_redist.x64.exe"; Parameters: "/install /quiet /norestart"; Description: "Installing the Visual C++ runtime..."; Check: "not regdwordatleast(HKLM\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64, Installed, 1)"
```

The `[Files]` Check keeps the installer from being unpacked when the runtime
is already there. `{tmp}` is deleted when setup exits. Prerequisites that
install for all users show their own UAC prompt in a per-user setup.

## Conditions (`Check`)

`Check:` takes an expression combining these functions with `and`, `or`,
`not` and parentheses. Arguments are separated by commas and may be quoted;
quote an argument that contains a comma. Parentheses inside an argument are
fine if they are balanced (`{pf32}\App (x86)\a.exe`) or quoted. Paths may use
[constants](#constants). SetupBuilder checks the syntax when building.

| Function | True when |
|---|---|
| `fileexists(path)` | The file exists |
| `direxists(path)` | The folder exists |
| `regkeyexists(key)` | The registry key exists. Keys start with `HKLM\`, `HKCU\` or `HKCR\`; `HKLM32\` and `HKCU32\` read the 32-bit view |
| `regvalueexists(key, name)` | The value exists |
| `regdwordatleast(key, name, number)` | The value is a DWORD of at least that number |
| `fileversionatleast(path, version)` | The file's version is at least that (`14.40.33810`) |
| `minversion(version)` | Windows is at least that version (`10.0.22000` = Windows 11) |
| `isadmin` | Setup runs with administrator rights |
| `allusers`, `currentuser` | Installing for all users / only the current user |
| `silent` | Silent install (`/S`) |
| `component(name)` | That [component](#components) is selected |

```ini
Check: "minversion(10.0.22000) and not fileexists({sys}\foo.dll)"
```

## Constants

Available in `DefaultDirName`, `[Shortcuts]`, `[Run]`, `[UninstallRun]`, `[UninstallDelete]`,
`[Registry]`, `[Associations]`, `AddToPath`, `Check` and the web UI's
`setup.expand` / `setup.exec`:

| Constant | Value |
|---|---|
| `{app}` | The install folder |
| `{src}` | Folder containing the installer |
| `{tmp}` | A private temporary folder, deleted when setup exits. When setup runs with administrator rights, only administrators can change it, so a program setup copies there and then runs cannot be swapped |
| `{win}`, `{sys}` | `C:\Windows`, `C:\Windows\System32` |
| `{pf}`, `{pf32}` | `C:\Program Files`, `C:\Program Files (x86)` |
| `{userpf}` | `%LOCALAPPDATA%\Programs` (per-user programs) |
| `{autopf}` | `{pf}` for all-users installs, `{userpf}` otherwise |
| `{localappdata}`, `{appdata}` | `%LOCALAPPDATA%`, `%APPDATA%` |
| `{commonappdata}` | `C:\ProgramData` |
| `{autoappdata}` | `{commonappdata}` for all-users installs, `{appdata}` otherwise |
| `{desktop}`, `{commondesktop}` | User / public desktop |
| `{programs}`, `{commonprograms}` | User / all-users Start Menu programs |
| `{startup}`, `{commonstartup}` | User / all-users Startup folder |
| `{userdocs}` | Documents |
| `{{` | A literal `{` |

## Complete example

See `Counter.setup` (classic wizard, annotated) and `CounterWeb.setup` (web
UI installer and uninstaller) in the `Examples` folder next to SetupBuilder.exe,
or in [`example/`](https://github.com/TheBlueBurger/win-installer/tree/main/example)
in the source repository. SetupBuilder's own installer is
[`dist/SetupBuilder.setup`](https://github.com/TheBlueBurger/win-installer/blob/main/dist/SetupBuilder.setup)
in the repository.
