# Architecture

## Components

```
SetupBuilder.exe / SetupBuilderCmd.exe        buildcore.cpp (shared)
  └─ embedded resource STUB or STUBLITE  ──copy──►  YourSetup.exe = stub + resources + payload
                                          ├─ CONFIG     setup configuration
                                          ├─ LICENSE    / INFO   (optional)
                                          ├─ WEBUI      custom installer UI (optional)
                                          ├─ UNINST     prebuilt uninstall.exe
                                          ├─ icon, manifest, version info
                                          └─ appended payload (compressed tar)
```

`stub.cpp` is a single Win32 program that acts as the installer, the
uninstaller or the silent installer, depending on its embedded `CONFIG`
resource and its command line. The builder never compiles anything. It copies
the stub and customises it with `UpdateResource`.

The stub is built four times. `STUB` includes the web UI host and the static
WebView2 loader. `STUBLITE` (`stub_lite.cpp`, which compiles `stub.cpp` with
`SB_NO_WEBUI`) has only the classic UI, so it contains no WebView2 code and is
about 140 KB smaller. Both contain the LZMA2 decoder and x86 filter (about 20 KB).
`UNSTUB` and `UNSTUBLITE` are the same without it (`SB_NO_DECODER`); they are
used for uninstallers, which never decompress anything. The builder uses
`STUB`/`UNSTUB` only for a program that gets a web UI folder (and
`UseCustomUI` is not `no`).

The stubs are compiled for size (`/O1`); the time-critical work is done by the
Windows decompressors, the LZMA2 decoder (built with `/O2`) and CNG hashing.
They link the C runtime dynamically from `ucrtbase.dll`, which is part of
Windows 10 and later (through the `api-ms-win-crt-*` API sets, which the
loader resolves without searching any folder), but the compiler runtime
(`vcruntime`) statically, so they need no Visual C++ Redistributable. That
saves about 100 KB per stub.

## Build pipeline (`buildcore.cpp`)

1. **Parse and validate** the project, reporting errors with line numbers.
2. **Collect files** from `[Files]` (wildcards, `recursesubdirs`, later entries
   override earlier ones).
3. **Resources**:
   - `CONFIG`: the setup configuration as UTF-16 lines, plus run entries and
     shortcuts.
   - The license and info texts.

   `CONFIG`, `LICENSE` and `INFO` are compressed with whichever of MSZIP,
   XPRESS Huffman and LZMS makes them smallest, behind a 16-byte header
   (magic `SPTX`, algorithm, size; see `common.h`). A text that does not get
   smaller is stored as it is, and the stub (`GetTextRes`) reads both forms.
   - The packed web UI folders.
   - The icon: a `.ico` file, or the Windows "software installer" stock icon
     by default.
   - A manifest: `asInvoker` or `requireAdministrator`, Common Controls v6,
     per-monitor-v2 DPI awareness.
   - Version info.
4. **Uninstaller.** A second copy of the stub with
   `Mode=uninstall`, the uninstaller web UI, and the same icon and manifest. It
   is stored in the installer as the `UNINST` resource and written out as
   `uninstall.exe` during installation.

   It is packed with LZMA2 against a *context*: data the installer contains
   anyway, which is mostly the same as the uninstaller's (`lzmatools.h`). The
   context is the installer stub's `.text` and `.rdata` sections, the icon
   images and the web UI. Both sides put it in the LZMA2 dictionary first, so
   only what differs is stored: about 50 to 70 KB instead of 0.5 to 1.6 MB.
   - If the two web UIs are the same, the packed `WEBUI` resource is the
     context. If they differ, both are used unpacked, so shared images are
     found; `uninstall.exe` then holds its page uncompressed. The builder does
     that only if the installer shrinks by more than `uninstall.exe` grows.
   - The payload binding, filled in later, counts as zeros. A signature changes
     neither section, so signed installers work the same.
   - The builder unpacks the result again and compares it. Setup checks the
     SHA-256 in the resource's header (magic `SPUN`) before writing the file.
5. **Payload.** The files are streamed into a tar archive:
   - Format: ustar, with pax headers for long or non-ASCII names and files
     over 8 GiB.
   - With the Windows algorithms (LZMS and the others), the tar stream is cut
     into 64 MiB chunks, compressed separately on up to 4 threads, and written
     to disk in order, so memory use stays bounded. Each compressed chunk is
     checked by decompressing it again. Chunks that don't shrink are stored
     uncompressed.
   - With LZMA2, the whole tar stream becomes one LZMA2 stream (one solid
     block, so the dictionary sees across the whole archive; the match finder
     runs on a second thread). The LZMA SDK encoder pulls its input, so it
     runs on its own thread and the tar writer queues data for it (at most
     64 MB ahead). The stream starts with the one-byte LZMA2 property (the
     dictionary size) and is written in 64 MiB verification blocks. The
     builder decodes every block again and fails if the result is not the
     input (compared by SHA-256).
   - With LZMA2, the code section of x86 and x64 programs first goes through the
     x86 filter (BCJ), which turns the relative targets of calls and jumps into
     absolute ones, so calls to the same function repeat. It is lossless. The
     pax record `SB.x86=<offset> <size>` names the filtered part of the file.
     The builder compresses a 1 MB sample both ways and uses the filter only if
     it helps (not for .NET code, for example), and decodes the result again to
     compare it. LZMS has such a filter built in.

## Payload layout

Resources have 32-bit sizes and are mapped into memory, so the payload is
**appended after the PE image** instead:

```
[PE image][chunk 0][chunk 1]...[ChunkInfo table][pad to 8][PayloadFooter]
[optional Authenticode certificate table]
```

`PayloadFooter` (magic `SPKFOOT5`) records:

- the compression algorithm
- the chunk count
- the total tar size
- the offsets of the data and the table
- slice information

Each `ChunkInfo` holds the compressed and raw sizes, a "stored" flag and a
SHA-256 of the chunk as stored. With LZMA2 (algorithm `0x4C32`), the entries
are the verification blocks of the one compressed stream instead: their raw
size is 0, and the footer's total tar size is checked once the stream ends. The
table is part of the `.exe`,
so an Authenticode signature on the `.exe` also vouches for slice files, which
it does not cover itself: a chunk whose SHA-256 does not match stops the
installation. The stub finds the footer at the end of its own file. If the file is
Authenticode-signed, it finds the footer just before the certificate table,
using the PE security directory. The builder pads the chunk table to a
multiple of 8 bytes, so the file already ends where a certificate table may
start and signing adds no padding after the footer.

With a sign command (see the README, "Code signing"), the builder signs the
uninstaller's temporary file after writing its resources and before reading
it into the `UNINST` resource, then the finished installer while it is still
the `.tmp` file. The command runs through `cmd /c` with `$f` replaced by the
quoted path; its output goes to the build log, and a non-zero exit code fails
the build before the old installer is replaced. The command comes from
`/SIGN=`, `SETUPBUILDER_SIGNTOOL` or `HKCU\Software\SetupBuilder`, never from
the project.

Windows refuses to start an `.exe` of 4 GiB or more. If the data would push
the installer past that limit (with 16 MiB to spare), the builder moves the
data into slice files: `<name>-1.bin`, `<name>-2.bin`, … (2 GiB each, or
`DiskSliceSize`). Only the chunk table and footer stay in the `.exe`. Slices
are found by the name recorded at build time, or by the `.exe`'s current name
if it was renamed (for example `Setup (1).exe`).

### Identical files

The builder hashes (SHA-256) every file that has the same size as another one.
A file identical to an earlier one is written as a tar hard-link entry
(type `1`) naming the earlier file, its target. Pax records carry two
SetupBuilder keys:

- `SB.target=1` on a target.
- `SB.copy=1` on a link entry that must be copied rather than hard-linked. That
  is always the case without `HardLinks=yes`, and otherwise for the exceptions
  listed in project-file.md.

The stub remembers where each target's content is on disk. If a target is not
installed (deselected component, false `Check:`, kept `onlyifdoesntexist`
file), its content is extracted to `{tmp}\shared` instead. A link entry then
goes through the same component, `Check:` and backup steps as a file.
Instead of being written, it is created with `CreateHardLinkW`, falling back to
`CopyFileW`. A spare in `{tmp}` is always copied, so the file gets the
permissions of its own folder. Later links then use that copy.

Updates move every existing file into the backup folder before writing, so
replacing one hard link never changes the others, and a rollback restores the
links as they were.

## Installation (`DoInstall`)

Before this, at startup, `CheckDowngrade` compares `AppVersion` with the
`DisplayVersion` of the Settings > Apps entry. For an older version it asks
(interactive) or exits with code 4 (silent, without `/ALLOWDOWNGRADE`).

1. Read the `uninstall.dat` of an existing installation. If it is there but
   cannot be read (after waiting up to 3 seconds for a brief lock), setup
   fails before changing anything: a new list without the old records would
   forget what is installed. Create the install folder. Delete `_setup_backup.<pid>` folders left by
   setups that are no longer running. On an update, ask the Restart Manager
   which programs have files of the existing installation open (the `F`
   records of `uninstall.dat` inside the install folder) and offer to close
   them, as the uninstaller does (`CheckInstallFilesInUse`). Cancel returns
   before any file is written; folders created so far are rolled back, but
   an all-users install folder that was already secured
   (`PrepareAdminDir`) stays so. Silent runs go on, closing them first with
   `/CLOSEAPPS`. Only programs in setup's own session are closed, never
   Explorer, critical processes or services.
2. Read and verify chunks (SHA-256), decompress them, and feed a streaming
   tar extractor. With LZMA2, each verification block is checked before any
   of it reaches the decoder, which streams its output to the extractor. Its
   memory use is about the dictionary size (128 MB by default, less for less
   data). The stream must end with its end mark and produce exactly the
   footer's tar size.
   - Paths with `..`, drive letters or `:` are rejected.
   - If a file is locked, the user gets **Retry/Cancel** (silent mode fails
     instead).
   - An existing file is moved into the hidden `_setup_backup.<pid>` folder
     before it is replaced (`BackupBeforeWrite`). The folder is inside the
     install folder, so the move is a rename.
   - Modification times are restored.
3. Create the selected shortcuts (`IShellLink`). Existing ones are backed up
   the same way.
4. Write `uninstall.exe` and `uninstall.dat`, merging with an existing
   `uninstall.dat` so that upgrades stay fully removable. Entries of the
   previous version inside the install folder that this version does not
   install are noted as obsolete.
5. **Point of no return.** Cancel is disabled from here on. The backups are
   deleted, and the obsolete files and any folders left empty are removed and
   dropped from `uninstall.dat` (`FinishUpdate`).
6. Register in Settings > Apps.
7. Run the `[Run]` entries.

If any step before the point of no return fails or is cancelled, everything
is rolled back:
- New files, folders and shortcuts are deleted, in reverse order.
- Replaced files are moved back from the backup folder.

## Running with administrator rights

Setups often start from Downloads and then run elevated. Programs running
without administrator rights can change Downloads, `%TEMP%` and folders that
users can write to, so the stub guards against these:

- **DLLs.** DLLs that are not KnownDLLs (`version`, `cabinet`, `comctl32`,
  `msimg32`, `dwmapi`, `bcrypt`) are delay-loaded. The first thing `wWinMain`
  does is `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`, so a DLL
  with one of those names next to the setup is never loaded. The builders do
  the same.
- **Temporary folders.** `{tmp}`, the uninstaller's temporary copy and the
  WebView2 data folder are new folders (`PrivateTempDir`). When elevated they
  go into the Windows temp folder (`TempBase`), where users cannot rename
  other people's folders, and only SYSTEM and Administrators can change them;
  otherwise into `%TEMP%`. Setup keeps a handle open on each, without
  `FILE_SHARE_DELETE`, so the folder cannot be renamed and replaced until
  setup deletes it. The uninstaller copy's delayed self-delete (`cmd`) is
  skipped for a path with characters `cmd` would interpret.
- **Elevated file operations outside the protected install folder**
  (`PathGuard`, `GuardParent`): before an elevated setup writes, moves or
  deletes a file in a folder users may be able to change (ProgramData, a
  file recorded in `uninstall.dat`, the log), it opens every folder from the
  volume root down without `FILE_SHARE_DELETE` and with real access (a
  handle that may only read attributes does not take part in sharing). None
  of them can then be renamed or swapped for a link, and it refuses if one
  already is a link. New files there are created with `CREATE_NEW`, so a link
  planted at the name makes it fail instead of being followed.
- **Deleting folders.** `DeleteTree` removes a junction or symbolic link
  itself, never what it points to; `DeleteTreeNoFollow` also checks every
  folder through a locked handle. Leftover WebView2 folders of crashed setups
  are locked before they are deleted, and when elevated only folders an
  elevated setup created are deleted.
- **The uninstaller's copy of itself** (`CopySelf`) is made from a handle
  that locks `uninstall.exe` and is checked to be the running image
  (`GetMappedFileName`), not by path: a file swapped after the UAC prompt is
  never copied and run.
- **Elevated web UIs** ignore the `WEBVIEW2_*` environment variables, and
  frames may only show setup's own pages. The browser itself drops
  administrator rights when an elevated setup starts it, and needs its data
  folder, so that one folder is open to the user as well; setup trusts nothing
  in it. This also means that the page is only as safe as the user's own
  session: a program of the same user could tamper with that browser.
- **`/PAGESTATE`** (`setup.switchScope`) comes from a process without
  administrator rights. It is limited to 4 KB of hex, and reaches the page as a
  string for `JSON.parse`, never as script.
- **The setup mutex** of an all-users installation is `Global\` and created
  with an administrators-only security descriptor; one someone else created
  first is ignored.
- **The payload.** The setup reads its payload from the `.exe` on disk, which
  can be swapped while it runs. The builder writes the SHA-256 of the chunk
  table and footer into a block in the stub's data section (`kBindMarker`).
  The stub reads that block from its mapped image and checks the table and
  footer against it every time it opens the payload. Each chunk is then
  checked against its own SHA-256 in the table.
- **The install folder of an all-users installation** (`PrepareAdminDir`)
  must be one that only Administrators, SYSTEM and TrustedInstaller can change
  (`IsAdminOnly`):
  - A new folder is created with a protected ACL (Administrators and SYSTEM
    full control, users read and run). In Program Files it is created with the
    inherited ACL, which is already protected.
  - An existing empty folder that users can change is replaced by a new,
    protected one.
  - An existing folder with files that users can change is refused, unless it
    holds an installation by an older SetupBuilder (`uninstall.dat`). That
    folder is rebuilt (`RebuildOldInstallDir`): renamed aside, replaced by a
    new protected folder, and its files moved in (folders are created new, so
    handles opened on the old ones stay with them). Links, files with several
    names and code files the old `uninstall.dat` does not list are left
    behind and deleted. Its old `uninstall.dat` may have been edited, so only
    its records for files and folders inside the install folder are kept.
  - The folders above it (`PrepareParents`) must not be replaceable by users
    either (`CannotBeReplaced`: no link, no delete or permission rights for
    users, and no "delete subfolders" on its parent). Missing ones are created
    protected; an unsafe one that holds only the way to the install folder is
    locked and protected (`TakeOverParent`), any other is refused. The folder
    page applies the same rules. Network folders are refused.
  - "Inside the install folder" is decided after resolving `..`
    (`IsInside`).
- **The uninstaller** only trusts `uninstall.dat` when it runs elevated if
  users cannot change it, its folder, or any folder above it
  (`ChainCannotBeReplaced`). Otherwise it removes only files and folders
  inside the install folder, runs no `[UninstallRun]` program from it, and
  leaves the registry and PATH alone.
- **The system PATH** gets a folder (`AddToPath`) only if users cannot change
  it or any folder above it.
- **Programs from `{src}`** (the folder setup was started from) are not run
  elevated unless users cannot change that folder.
- **Per-user installations** never run elevated. A per-user setup or
  uninstaller started with "Run as administrator" by a UAC administrator
  restarts itself with the desktop shell's token (`DropElevation`).
- **Programs and links.** Post-install programs and links in the license,
  information text or web UI open as the signed-in user, never with
  administrator rights; links only for http, https and mailto. If that is not
  possible, they are not opened (unless there is no limited token, as with UAC
  turned off). `setup.exec` looks up a program given without a folder only in
  System32, the Windows folder and PATH, never next to the setup.
- **The web UI.** Messages are accepted only when WebView2 reports the
  `https://setup.local` origin, and are ignored when it cannot report one.

## Registry use

Apart from what the project asks for (`[Registry]`, `[Associations]`,
`AddToPath`), the only registry write is the standard uninstall key
`Software\Microsoft\Windows\CurrentVersion\Uninstall\<AppId>`. It goes under
HKCU for per-user installs and under HKLM for elevated all-users installs, and
holds:

- display name, version, publisher, URL and icon
- install location
- `UninstallString` and `QuietUninstallString`
- estimated size and install date
- `NoModify` and `NoRepair`

On startup, setup reads `InstallLocation` from this key to suggest the
previous folder when upgrading. `CreateUninstallRegKey=no` disables the key
entirely.

## Uninstallation

`uninstall.dat` is a UTF-16 list of what was installed:

- `F<tab>path`: files (including shortcuts, `uninstall.exe` and the list
  itself)
- `W<tab>path`: files the setup page created with `setup.writeTextFile`.
  They are removed like `F`, but an update never treats them as obsolete. The
  page's `setRegistryValue` adds `V` and `E` records. These are appended to the
  list after installation (`RecordInUninstallLog`)
- `D<tab>path`: folders, removed if empty
- `R<tab>HKCU\…`: the Settings > Apps key
- `M<tab>user` or `M<tab>global`: the install scope. For `global`, the
  uninstaller restarts itself with administrator rights
- `C<tab>name\x1F1` (or `0`): whether each component was installed. Setup
  reads this to preselect the components on an update; components it doesn't
  list keep their default. Files and shortcuts of a component cleared during
  an update are removed as obsolete, and its registry records are undone (see
  `RemoveDeselected`)
- Changes made after the point of no return. Value names and data are
  separated from the key by `\x1F`:
  - `K` (delete the key), `E` (delete the key if empty) and `V` (delete a
    value), for `[Registry]`
  - `O` (delete the key if its `shell\open\command` still points into the
    install folder) and `A` (clear an extension's default if it is still our
    ProgId), for `[Associations]`
  - `N` (remove a folder from `PATH`)

The uninstaller undoes these first: values, then key trees, then empty keys,
deepest first. Then it removes the files. It never deletes the key tree of a
key that Windows or many programs share (`IsSharedRegKey`), also when an
older setup recorded one.

If `uninstall.dat` cannot be read or has no records, the uninstaller fails
(exit code 1) without removing anything, itself included, so the user can try
again.

The uninstaller cannot delete itself while it is running, so it works in two
stages:

1. `uninstall.exe` (in the install folder) asks for confirmation, unless a web
   UI will do that. It then copies itself (`CopySelf`) to a private folder (see `PrivateTempDir`)
   (`uninst-<pid>-<n>\uninstall.exe`) and starts the copy with
   `/UNINSTALLDIR=… /WAITPID=… /RESULT=…`. `/RESULT` is the inherited write
   end of a pipe, the only handle the copy inherits. Stage 1 then waits on the
   pipe and exits with the result. So `uninstall.exe /S` returns only once the
   app has been removed, with the real exit code.
2. The temporary copy takes the app's setup mutex (named after `AppId`;
   installers take it too, and silent runs wait for it). It shows the web UI
   (or the classic message boxes). Before changing anything it asks the
   Restart Manager which programs have any of the files to delete open
   (`CheckFilesInUse`). If there are some, a dialog lists them and offers to
   ask them to close (`RmShutdown`, as at Windows shutdown; Explorer, critical
   processes and services are never closed), Retry, Continue anyway or Cancel.
   Nothing has been changed at that point, so Cancel leaves the installation
   intact (exit code 2; a web UI gets `done` with `cancelled: true` and may
   call `uninstall()` again). It then runs `[UninstallRun]`, and if that ran
   anything, checks again without offering Cancel. It then deletes the
   files (a file that still cannot be deleted gets Retry / Skip / Skip all),
   then the `[UninstallDelete]` entries (`DeleteExtras`). Their paths are
   checked again with `UninstallDeleteError`. Every folder from the constant's
   folder down to the target is opened and held without `FILE_SHARE_DELETE`
   (`LockedDir`), so it cannot be swapped for a link meanwhile, and the entry
   is skipped if any of them is a link or junction. Inside a deleted tree,
   links are removed without being followed (`DeleteTreeNoFollow`). An
   all-users uninstall skips per-user constants. Then the folders are removed
   deepest first, then the registry key. The key is deleted
   only if its `UninstallString` still points at this installation. It leaves
   out stage 1's `uninstall.exe`, which is still running. Silent uninstalls
   never ask: they log the programs and leave the files in use behind
   (with `/CLOSEAPPS`, after asking the programs to close).
3. It writes the result to the pipe and waits for stage 1 to exit. Then it
   deletes `uninstall.exe`, retrying for a few seconds, and removes the folders
   that are now empty.
4. As its very last action, after any message box has closed, the temporary
   copy starts a hidden `cmd` (with full paths, in System32) that deletes it
   and its folder a couple of seconds after it exits.

## Web UI hosting (`stub_webui.inl`)

- **WebView2 check:** `GetAvailableCoreWebView2BrowserVersionString` checks
  that the runtime is installed. The static WebView2 loader is linked in, so
  no `WebView2Loader.dll` needs to be shipped.
- **Serving files:** the UI files come from the `WEBUI` resource
  (LZMS-compressed). A `WebResourceRequested` handler serves them from memory
  at `https://setup.local/`, so nothing is extracted to disk.
- **Navigation:** navigation outside that origin is cancelled. `http(s)` and
  `mailto:` links open in the default browser.
- **Locked-down browser:** DevTools, context menus, browser accelerators,
  zoom, autofill and swipe navigation are disabled. `/WEBDEVTOOLS`
  re-enables DevTools.
- **The `window.setup` API:** a script injected with
  `AddScriptToExecuteOnDocumentCreated` defines it, together with
  `setup.info`.
  - Calls are JSON messages (`postMessage`) with request ids. Setup only
    accepts them from the `setup.local` origin, and handles them outside the
    WebView2 callback, so commands may show modal dialogs.
  - `setup.exec` runs on a worker thread.
  - Install and uninstall progress comes from the same worker-thread
    notifications the classic UI uses, forwarded as events.
- **Showing the window:** it stays hidden until the first navigation
  completes, then the controller is explicitly made visible (it was created
  while the window was hidden). If WebView2 is missing, or the page fails to
  load within 20 seconds, setup falls back to the classic UI, or reports an
  error when the fallback is disabled.
- **Silent installs** (`CustomUISilent`): the page runs in a window that is never
  shown, until `setup.show()`. A hidden page that does nothing for two minutes is
  closed (`kIdleTimer`).
- **Focus:** Windows opens the UAC prompt in front only for a program that has the
  focus, and does not let a program take it from another. So setup takes it
  before asking (`TakeForeground`, `PromptOwner`), the first window stays until
  the elevated copy's is there, and `finish()` waits for the app's window
  (`FocusStartedProgram`).
- **Temporary data:** WebView2's user-data folder is created in `%TEMP%` (elevated:
  the Windows temp folder) and
  deleted on exit. Folders left behind by crashed setups are deleted on the
  next start.

## Source map

| File | Responsibility |
|---|---|
| `common.h` | Payload/footer/chunk structures, resource names, `Config` (de)serialisation, string helpers |
| `stub.cpp` | Runtime: argument parsing, classic wizard, extraction, shortcuts, registry, uninstall, silent mode |
| `stub_lite.cpp` | Builds `stub.cpp` without the web UI (classic-only runtime) |
| `stub_webui.inl` | WebView2 host, JSON bridge, `window.setup` commands (`exec`, `deletePath`, …) |
| `buildcore.cpp` | Project model, parser/serializer, validation, tar writer, parallel compression, data slicing, resources, icons, version info |
| `builder_cli.cpp` | Command-line front end |
| `builder_gui.cpp` | Dialog-based editor and build runner |
