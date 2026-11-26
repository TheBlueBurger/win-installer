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

The stub is built twice. `STUB` includes the web UI host and the static
WebView2 loader. `STUBLITE` (`stub_lite.cpp`, which compiles `stub.cpp` with
`SB_NO_WEBUI`) has only the classic UI, so it contains no WebView2 code and is
about 160 KB smaller. The builder picks one for the installer and one for the
uninstaller: `STUB` only for the ones that get a web UI folder (and
`UseCustomUI` is not `no`).

## Build pipeline (`buildcore.cpp`)

1. **Parse and validate** the project, reporting errors with line numbers.
2. **Collect files** from `[Files]` (wildcards, `recursesubdirs`, later entries
   override earlier ones).
3. **Resources**:
   - `CONFIG`: the setup configuration as UTF-16 lines, plus run entries and
     shortcuts.
   - The license and info texts.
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
5. **Payload.** The files are streamed into a tar archive:
   - Format: ustar, with pax headers for long or non-ASCII names and files
     over 8 GiB.
   - The tar stream is cut into 64 MiB chunks and compressed on up to 4
     threads.
   - Each compressed chunk is checked by decompressing it again.
   - Chunks that don't shrink are stored uncompressed.
   - The chunks are written to disk in order, so memory use stays bounded.

## Payload layout

Resources have 32-bit sizes and are mapped into memory, so the payload is
**appended after the PE image** instead:

```
[PE image][chunk 0][chunk 1]...[ChunkInfo table][pad to 8][PayloadFooter]
[optional Authenticode certificate table]
```

`PayloadFooter` (magic `SPKFOOT3`) records:

- the compression algorithm
- the chunk count
- the total tar size
- the offsets of the data and the table
- slice information

Each `ChunkInfo` holds the compressed and raw sizes, a "stored" flag and a
CRC-32. The stub finds the footer at the end of its own file. If the file is
Authenticode-signed, it finds the footer just before the certificate table,
using the PE security directory.

Windows refuses to start an `.exe` of 4 GiB or more. If the data would push
the installer past that limit (with 16 MiB to spare), the builder moves the
data into slice files: `<name>-1.bin`, `<name>-2.bin`, … (2 GiB each, or
`DiskSliceSize`). Only the chunk table and footer stay in the `.exe`. Slices
are found by the name recorded at build time, or by the `.exe`'s current name
if it was renamed (for example `Setup (1).exe`).

## Installation (`DoInstall`)

1. Create the install folder.
2. Read and verify chunks (CRC-32), decompress them, and feed a streaming
   tar extractor.
   - Paths with `..`, drive letters or `:` are rejected.
   - If a file is locked, the user gets **Retry/Cancel** (silent mode fails
     instead).
   - Modification times are restored.
3. Create the selected shortcuts (`IShellLink`).
4. Write `uninstall.exe` and `uninstall.dat`, merging with an existing
   `uninstall.dat` so that upgrades stay fully removable.
5. **Point of no return.** Cancel is disabled from here on.
6. Register in Settings > Apps.
7. Run the `[Run]` entries.

If any step before the point of no return fails or is cancelled, everything
created so far is rolled back: new files, folders and shortcuts are deleted in
reverse order.

## Registry use

The only registry write is the standard uninstall key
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
- `D<tab>path`: folders, removed if empty
- `R<tab>HKCU\…`: the Settings > Apps key

The uninstaller cannot delete itself while it is running, so it works in two
stages:

1. `uninstall.exe` (in the install folder) asks for confirmation, unless a web
   UI will do that. It then copies itself to `%TEMP%`, starts the copy with
   `/UNINSTALLDIR=… /WAITPID=…`, and exits.
2. The temporary copy waits for stage 1 to exit and shows the web UI (or the
   classic message boxes). It runs `[UninstallRun]`, deletes the files, then
   the folders deepest first, then the registry key. The key is deleted only
   if its `UninstallString` still points at this installation.
3. As its very last action, after any message box has closed, the temporary
   copy starts a hidden `cmd` that deletes it a couple of seconds after it
   exits.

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
- **Temporary data:** WebView2's user-data folder is created in `%TEMP%` and
  deleted on exit. Folders left behind by crashed setups are deleted on the
  next start.

## Source map

| File | Responsibility |
|---|---|
| `common.h` | Payload/footer/chunk structures, resource names, `Config` (de)serialisation, string and CRC-32 helpers |
| `stub.cpp` | Runtime: argument parsing, classic wizard, extraction, shortcuts, registry, uninstall, silent mode |
| `stub_lite.cpp` | Builds `stub.cpp` without the web UI (classic-only runtime) |
| `stub_webui.inl` | WebView2 host, JSON bridge, `window.setup` commands (`exec`, `deletePath`, …) |
| `buildcore.cpp` | Project model, parser/serializer, validation, tar writer, parallel compression, data slicing, resources, icons, version info |
| `builder_cli.cpp` | Command-line front end |
| `builder_gui.cpp` | Dialog-based editor and build runner |
