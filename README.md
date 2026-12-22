# SetupBuilder

SetupBuilder turns a folder of files into a single-file Windows installer
(`setup.exe`), written in C++ against the raw Win32 API with no runtime
dependencies.

You can edit projects in a GUI or build them from scripts with a
command-line compiler. The installers it produces have:

- **A classic setup wizard** with welcome, license, information, install
  location, additional tasks, ready, progress and finish pages. They are
  DPI-aware and have keyboard support.
- **An optional custom HTML/CSS/JavaScript UI**, for both the installer and
  the uninstaller, hosted in Microsoft Edge WebView2. It falls back to the
  classic UI if WebView2 is missing (see [docs/webui.md](docs/webui.md)).
- **Strong compression**: LZMS from the Windows Compression API by default,
  in 64 MiB chunks, or **LZMA2** as one stream with a large dictionary
  (about 20% smaller for large apps). Every 64 MiB of data is checked against
  a SHA-256 before it is used.
- **No practical size limit.** Payloads that would push the `.exe` past the
  4 GiB limit Windows can run are split automatically into `setup-1.bin`,
  `setup-2.bin`, and so on.
- **Shortcuts** on the desktop, in the Start Menu or in the Startup folder.
  Any of them can be optional, shown as checkboxes.
- **Programs to run** during installation, as Finish-page checkboxes, or
  before uninstalling.
- **An uninstaller** (`uninstall.exe`) and an entry in **Settings > Apps**.
  It reuses the previous install folder on upgrades.
- **Silent installs** (`/S /DIR= /LOG= /NORUN`) with meaningful exit codes,
  and support for apps that update themselves (`/UPDATE`, `/WAITPID`).
- **Rollback** if installation fails or is cancelled, including files an
  update replaced. Before an update and before uninstalling, setup lists the
  programs that are using the app's files and can close them.
- **Downgrade protection:** setup asks before it installs an older version
  over a newer one (silently, it refuses with exit code `4`).
- **Code signing:** a sign command of your choice signs `uninstall.exe` before
  it is embedded and then the installer.
- **Cleanup on uninstall** of files the app created itself, such as logs and
  caches (`[UninstallDelete]`).
- **Per-user** (no UAC) or **all-users** (elevated) installs, or let the user
  choose.
- **Registry entries, file associations and URL protocols**, and adding a
  folder to **PATH**. All of them are undone on uninstall.
- **Files outside the install folder** (settings in `%APPDATA%` and similar),
  optionally kept on uninstall or never overwritten.
- **Prerequisites and conditions:** a minimum Windows version, and `Check:`
  expressions that install files or run programs only when needed.
- **Components:** optional or required parts, such as language packs or
  extra features, chosen on a Select Components page. Updates remember what
  was installed, and deselecting a component removes it.

> The release installer for SetupBuilder itself (`dist/`) is built with
> SetupBuilder, using a custom web UI for both install and uninstall.

> **Made with AI.** SetupBuilder is developed with
> [Claude Code](https://www.anthropic.com/claude-code), Anthropic's AI coding
> assistant. Claude wrote most of the code and documentation. The maintainer
> decides what gets built, tests the results and reviews every release.

## Contents

- [Quick start](#quick-start)
- [Building from source](#building-from-source)
- [Using SetupBuilder](#using-setupbuilder)
- [A minimal project](#a-minimal-project)
- [Installer command line](#installer-command-line)
- [Repository layout](#repository-layout)
- [Documentation](#documentation)
- [Limitations](#limitations)
- [How it is made](#how-it-is-made)
- [License](#license)
- [Third-party software](#third-party-software)

## Quick start

1. Download `SetupBuilderSetup.exe` from the
   [latest release](https://github.com/TheBlueBurger/win-installer/releases/latest)
   and install it (no administrator rights needed), or build from source with
   `build.cmd` (see below).
2. Start `SetupBuilder.exe` and choose **File > Open**. Pick
   `example\Counter.setup` (classic wizard) or `example\CounterWeb.setup`
   (web UI installer and uninstaller).
3. Press **F9** to build, then **F5** to run the installer you just built.

## Building from source

Requirements:

- Windows 10 or 11, x64
- Visual Studio 2022 or later with the **Desktop development with C++**
  workload (MSVC and the Windows SDK). `build.cmd` finds it with `vswhere`.
- `curl` and `tar`, which are built into Windows 10 and later. They are used
  once to download the Microsoft Edge WebView2 SDK from NuGet into `deps\`,
  which is checked against a pinned SHA-256.

```bat
build.cmd
```

The build runs these steps:

| Step | Output |
|---|---|
| Installer runtime | `build\stub.exe` (embedded into both tools) |
| Command-line compiler | `SetupBuilderCmd.exe` |
| GUI | `SetupBuilder.exe` |
| Example app and installers | `example\Output\CounterSetup.exe`, `example\Output\CounterWebSetup.exe` |
| SetupBuilder's own installer | `dist\Output\SetupBuilderSetup.exe` |

Both tools are self-contained, single `.exe` files: the installer runtime is
embedded as a resource, so building installers needs no compiler.

## Using SetupBuilder

### GUI: `SetupBuilder.exe`

| Tab | Contents |
|---|---|
| **Application** | Name, version, publisher, copyright, website, per-user or all-users install, default folder, output file, minimum Windows version, folders to add to `PATH` |
| **Files** | Files and folders to install (supports drag and drop from Explorer); "don't replace" and "keep on uninstall" |
| **Shortcuts** | Start Menu, desktop and Startup shortcuts with working folder and icon, optionally offered as checkboxes |
| **Run Programs** | Programs to run during install, from the Finish page, or before uninstalling |
| **Components** | Parts the user can choose, such as language packs |
| **Registry** | Registry keys and values, and what happens to them on uninstall |
| **File Types** | File extensions and link protocols (`myapp://`) that open with the app |
| **Cleanup** | Files and folders the app creates itself (logs, caches) that the uninstaller removes too |
| **Options** | License and information files, setup icon, wizard color, compression, data slicing, hard links, uninstaller and Settings > Apps entry |
| **Web UI** | Folders with custom HTML installer and uninstaller pages, window sizes, fallback |

Every file, shortcut, program, registry entry and file type has a
**Condition** field for a `Check:` expression. **Insert...** next to it adds
the common conditions (Windows version, files, registry values, all users or
current user, silent install, a component, a missing Visual C++ runtime), and
SetupBuilder checks the expression when you click OK. The lists show each
entry's components and condition in an **Only when** column.

Keyboard shortcuts: **Ctrl+N/O/S** (new, open, save), **F9** (build),
**F5** (test the built installer). The **File** menu lists the last eight
projects, and dropping a `.setup` file on the window opens it. Projects are
plain-text `.setup` files, the same format the command-line compiler reads.
Saving from the GUI rewrites the file without comments.

### Code signing

**Build > Code Signing** sets a command that signs each build, with `$f`
where the file name goes:

```
signtool sign /a /fd sha256 /tr http://timestamp.digicert.com /td sha256 $f
```

SetupBuilder signs `uninstall.exe` before it embeds it in the installer, then
the finished installer. Signing the installer yourself afterwards cannot reach
the uninstaller inside it. If the command fails, the build fails and the
previous installer is kept; **Cancel** also stops a sign command that is
still running. The command runs through `cmd`, so an output path containing
`%`, `!` or `^` cannot be signed.

The command is a setting of the person building, stored in
`HKCU\Software\SetupBuilder`, not part of the project: opening someone
else's project can never run a command. `SetupBuilderCmd` uses it too, or the
`SETUPBUILDER_SIGNTOOL` environment variable (for build servers), or
`/SIGN="..."`.

### Command line: `SetupBuilderCmd.exe`

```
SetupBuilderCmd.exe <project.setup> [/O<output.exe>] [/Q] [/SIGN="command" | /NOSIGN]
```

| Option | Meaning |
|---|---|
| `/O<file>` | Override `OutputFile` |
| `/Q` | Quiet: only print warnings and errors |
| `/SIGN="command"` | Sign with this command (`$f` is the file). Default: `SETUPBUILDER_SIGNTOOL`, else the command set in the GUI, if turned on there |
| `/NOSIGN` | Do not sign |

Exit codes: `0` success, `1` build error (with the project line number),
`2` usage error.

## A minimal project

```ini
[Setup]
AppName=My App
AppVersion=1.2.0
AppPublisher=Example Corp

[Files]
Source: "bin\*"; DestDir: "{app}"; Flags: recursesubdirs

[Shortcuts]
Name: "My App"; Location: startmenu; Target: "{app}\MyApp.exe"

[Run]
Filename: "{app}\MyApp.exe"; Description: "&Launch My App"; Flags: postinstall nowait
```

This builds `Output\My AppSetup.exe`. By default it is a per-user install into
`%LOCALAPPDATA%\Programs\My App`, with an uninstaller and an entry in
Settings > Apps. Every directive, section, flag and constant is documented in
[docs/project-file.md](docs/project-file.md).

## Installer command line

Installers built with SetupBuilder accept:

| Switch | Meaning |
|---|---|
| `/S`, `/SILENT`, `/VERYSILENT`, `/QUIET` | Install without any UI (a web UI with `CustomUISilent=yes` may still [show itself](docs/webui.md#silent-installs)) |
| `/P` | Passive, as the updaters of some frameworks pass it: like `/S`, but a web UI with `CustomUISilent=yes` can show its progress |
| `/DIR="path"` | Install folder (default: the previous installation's folder, else `DefaultDirName`) |
| `/NORUN` | Skip post-install programs |
| `/LOG="file"` | Write a detailed log (also records web UI script errors). A relative path is relative to the current folder |
| `/WAITPID=pid` | First wait, up to 60 seconds, for that process to exit (see [Updating from the app](#updating-from-the-app)) |
| `/UPDATE` | Only update an existing installation. If the app is not installed, setup installs nothing and exits with code `3` |
| `/ALLUSERS`, `/CURRENTUSER` | Install for all users or only the current user, when the setup lets the user choose (`InstallScope=preferuser` or `preferglobal`) |
| `/COMPONENTS="a,b"` | Install exactly these [components](docs/project-file.md#components), plus the required ones. Without it, an update keeps the installed components |
| `/CLOSEAPPS` | Silent installs and uninstalls: ask programs that use the app's files to close, as Windows does when shutting down. Without it, a silent update fails (and is rolled back) on a file in use |
| `/ALLOWDOWNGRADE` | Install even if a newer version is installed (silent installs otherwise exit with `4`) |
| `/NATIVEUI` | Use the classic wizard even if a web UI is included (when fallback is allowed) |
| `/WEBDEVTOOLS` | Enable developer tools (F12) in the web UI |
| `/?` | Show this help |

Exit codes: `0` success, `1` failed (changes rolled back), `2` cancelled,
`3` not installed (only with `/UPDATE`), `4` a newer version is installed
(silent installs without `/ALLOWDOWNGRADE`).

Before an update changes anything, setup checks whether programs have files
of the installation open. Interactively, it lists them and offers to close
them, to continue, or to cancel. It never closes Explorer, critical
processes or services. If the Settings > Apps entry shows a newer version
than the setup's `AppVersion`, setup asks before replacing it.

With `/UPDATE`, the app counts as installed when its Settings > Apps entry
points to an existing folder, or when the target folder (`/DIR`, or else
`DefaultDirName`) contains `uninstall.dat`. A setup built with
`Uninstaller=no` has neither, so `/UPDATE` always exits with `3` there.

`uninstall.exe` (in the install folder, also started from Settings > Apps)
accepts `/S`, `/LOG=`, `/CLOSEAPPS`, `/NATIVEUI` and `/WEBDEVTOOLS`. The
NSIS-style form `uninstall.exe _?=<install folder>` (for tools that expect it)
uninstalls in place, without a temporary copy, leaves `uninstall.exe` for the
caller to delete, and uses NSIS's exit codes: `0` removed, `1` cancelled, `2`
failed. It exits once the app
has been removed: `0` removed, `1` failed or some items could not be
removed, `2` cancelled. Only one setup or uninstaller of an app runs at a
time; a silent one waits for the other to finish, so an install started right
after `uninstall.exe /S` is safe.

### Updating from the app

[docs/updates.md](docs/updates.md) is the full guide to shipping new versions.

SetupBuilder has no update checker, but an app can update itself with a newer
setup. Run on top of an existing install, setup reuses its folder and updates
the Settings > Apps entry. On a PC without the app it does a normal first
install, unless you pass `/UPDATE`: then it installs nothing and exits with
code `3`. That way, if the user uninstalls the app while an update is under
way, the update doesn't install it again.

1. Download the new setup to `%TEMP%` and verify it (a SHA-256 from your
   server, or its Authenticode signature).
2. Start it with `/S /UPDATE /WAITPID=<the app's process ID>`, then exit the app.
   Setup waits for the app to close, so its files are no longer in use.
3. A `postinstall` entry in `[Run]` (without `skipifsilent`) starts the new
   version afterwards. Add `/NORUN` to skip it.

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

Per-user setups (`PrivilegesRequired=lowest`) update without any prompt.
Setups that need administrator rights show the UAC prompt even with `/S`.

How a setup updates an existing installation, whether started by the app or
by hand:

- It installs over the old version in place; it doesn't uninstall first.
  Files the user or the app created in the folder are left alone.
- Each file it replaces is first moved to a hidden `_setup_backup.<pid>`
  folder in the install folder. If the update fails or is cancelled, those
  files are put back, so the previous version stays intact. The backups are
  deleted once the update succeeds.
- Files that the previous version installed in the install folder, but the
  new version doesn't, are deleted, along with folders that become empty.
  They are also removed from `uninstall.dat`. So are shortcuts the new
  version no longer defines, and the files and shortcuts of components that
  were cleared. A shortcut the new version still defines, but which the user
  chose not to create this time, is left alone.

## Repository layout

```
build.cmd              Builds everything (see above)
common.h               Payload format and config shared by the tools and the runtime
stub.cpp               Installer/uninstaller runtime: wizard, extraction, shortcuts,
                       registry, uninstall, silent mode
stub_webui.inl         WebView2 host and the window.setup API for custom UIs
buildcore.h/.cpp       Project model, .setup parser/writer, the build itself
builder_cli.cpp        SetupBuilderCmd.exe
builder_gui.cpp/.rc    SetupBuilder.exe (dialog-based GUI)
resource.h             GUI resource IDs
builder.ico            Application icon (generated by tools\make-icon.ps1)
docs/                  Project file reference, web UI API (webui.md), architecture notes
example/               Example app (src/), classic and web UI projects, web UI pages
dist/                  Installer project for SetupBuilder itself
tools/                 Helper scripts
```

## Documentation

- [docs/project-file.md](docs/project-file.md): complete `.setup` reference
- [docs/updates.md](docs/updates.md): shipping new versions of your app (what to keep the same, what an update does, updating from inside the app, testing an update)
- [docs/webui.md](docs/webui.md): building custom HTML installer and uninstaller pages
- [docs/tauri.md](docs/tauri.md): an installer for Tauri apps that works with their updater and takes over copies from Tauri's own installers
- [docs/architecture.md](docs/architecture.md): how installers are put
  together (payload format, slicing, uninstall flow, registry use, WebView2
  hosting)

## Limitations

- x64 only. The installers run on Windows 10 and 11.
- The UI text is English only.
- Code signing runs your own sign command (signtool or similar); SetupBuilder
  does not manage certificates. Signed installers have been tested with a
  self-signed certificate.
- The version check compares the numbers at the start of `AppVersion` (up to
  four, as in `2.6.1`), and only when the app has a Settings > Apps entry.
- The Settings > Apps entry supports uninstall only (no Modify/Repair).
- Custom web UIs need the Microsoft Edge WebView2 Runtime. It ships with
  Windows 11 and is present on nearly all Windows 10 PCs. Without it, setup
  falls back to the classic UI unless `CustomUIFallback=no`.

## How it is made

SetupBuilder is written with Claude, Anthropic's AI model, in Claude Code. Most
of the C++ code, the web UI pages, the build scripts and this documentation
were generated by Claude from the maintainer's requests. Claude and the
maintainer test the changes on Windows before committing them. That includes
building, installing, updating and uninstalling test projects and
SetupBuilder's own installer.

The code is not formally audited. Review it as you would any other
dependency before using it for important software.

## License

SetupBuilder is released under the [MIT License](LICENSE). Installers you
build with it are yours to license as you wish. Those with a web UI include
third-party code whose notice must go with them, as described below.

## Third-party software

SetupBuilder, and every installer it produces with a web UI, statically links
the **Microsoft Edge WebView2 loader** from the
[Microsoft.Web.WebView2](https://www.nuget.org/packages/Microsoft.Web.WebView2)
SDK. The SDK's BSD-style license requires its copyright notice to accompany
binary redistributions. See
[dist/THIRD-PARTY-NOTICES.txt](dist/THIRD-PARTY-NOTICES.txt), and include that
notice with installers you distribute. Installers whose setup and uninstaller
both use the classic UI do not contain the loader.

SetupBuilder and its installers also contain the LZMA2 encoder and decoder
from the **[LZMA SDK](https://www.7-zip.org/sdk.html)** by Igor Pavlov, which
is in the public domain: no notice is required. `build.cmd` downloads the SDK
source and checks it against a pinned SHA-256.
