# Building and testing installers from scripts

This page is for scripts, CI jobs and AI agents that create an installer and
check that it works without anyone clicking through it. The project format is
in [project-file.md](project-file.md), and the web UI API is in
[webui.md](webui.md).

## Finding the compiler

`SetupBuilderCmd.exe` is the command-line compiler. SetupBuilder's installer
does not add it to `PATH`. It is in one of these places:

- `%LOCALAPPDATA%\Programs\SetupBuilder\SetupBuilderCmd.exe`, after installing
  SetupBuilder.
- The repository root, after running `build.cmd`.

```powershell
$sb = "$env:LOCALAPPDATA\Programs\SetupBuilder\SetupBuilderCmd.exe"
& $sb MyApp.setup /Q              # /Q: only warnings and errors
if ($LASTEXITCODE -ne 0) { throw "build failed" }
```

Exit codes:

- `0`: success.
- `1`: build error. The message names the project line, such as
  `Line 12: unknown flag "bogus"`. Fix it and build again.
- `2`: usage error.

`/O<file>` overrides `OutputFile`.

To sign the output, pass `/SIGN="command"` with `$f` where the file name goes,
or set the `SETUPBUILDER_SIGNTOOL` environment variable on the build machine.
SetupBuilder signs `uninstall.exe` before embedding it, then the installer; a
failing sign command fails the build (exit code `1`). `/NOSIGN` turns signing
off, also when it is turned on in the GUI.

```powershell
& $sb MyApp.setup /Q "/SIGN=signtool sign /sha1 $thumbprint /fd sha256 /tr http://timestamp.digicert.com /td sha256 `$f"
```

Paths in a project (`Source:`, `LicenseFile`, `CustomUI`, `OutputFile`, ...)
are relative to the **project file**, not to the current folder. A script that
writes a project somewhere else should use absolute paths.

## Testing an installer safely

The installer changes the real system: the files, the Settings > Apps entry,
and any shortcuts, registry values, file associations and PATH entries the
project defines. To keep test runs from touching anything real:

- Give the test project its own `AppId` and `AppName`, such as
  `MyAppTest`. Otherwise the test updates a real installation of the app (setup
  reuses the folder recorded under the `AppId`), and uninstalling it removes
  the real one.
- Install per user (`InstallScope=user`, the default) into a scratch folder:
  `/S /DIR="C:\path\to\scratch\app"`. All-users installs show a UAC prompt
  that only a person can approve.
- Always pass `/LOG="file"`. In silent mode it is the only place that says why
  an installation failed. It also records `Check:` results, each file written,
  and web UI script errors. The uninstaller's log lists each file, folder and
  registry entry it removed, and anything it could not remove.
- Remove the test install with `"<install folder>\uninstall.exe" /S`. It
  returns once the app has been removed, with exit code `0` (removed), `1`
  (failed or some items could not be removed) or `2` (cancelled).
  Close the app first: a silent uninstall never asks about files in use. It
  logs the programs using them ("Files are in use by:"), leaves those files
  behind and returns `1`. With `/CLOSEAPPS`, it asks those programs to close
  first.
- A silent update over a running app fails on the first file in use and is
  rolled back. Pass `/CLOSEAPPS` to have setup ask the programs to close
  first, or `/WAITPID=` when the app starts the update itself.

Installer exit codes:

- `0`: success.
- `1`: failed. Changes are rolled back.
- `2`: cancelled.
- `3`: not installed (only with `/UPDATE`).
- `4`: a newer version is installed, so nothing was changed. Pass
  `/ALLOWDOWNGRADE` to install the older version anyway, for example to test
  an update from an older version after a newer one was installed.

Wait for the process itself, not for its children. In PowerShell,
`Start-Process -Wait` also waits for every process the installer starts (a
program from `[Run]` with `nowait`, say). Use the process object instead:

```powershell
function Invoke-Setup($exe, $arguments) {
    $p = [Diagnostics.Process]::Start($exe, $arguments)
    $p.WaitForExit()
    $p.ExitCode
}
$scratch = "$env:TEMP\myapp-test"
$code = Invoke-Setup "Output\MyAppTestSetup.exe" "/S /NORUN /DIR=`"$scratch\app`" /LOG=`"$scratch\install.log`""
if ($code -ne 0) { Get-Content "$scratch\install.log" -Tail 20; throw "install failed: $code" }
# ... check the files, registry values, shortcuts ...
$code = Invoke-Setup "$scratch\app\uninstall.exe" "/S /LOG=`"$scratch\uninstall.log`""
```

Pass the argument string as above, or build it in a variable first. Do not
write the call inside a `"$( ... )"` subexpression of another string. There
PowerShell drops the escaped quotes (`` `" ``) around the paths, so setup
receives `/LOG= C:\...` and writes no log.

Things to check after a test install:

- The files in the install folder, and `uninstall.dat`. It lists everything
  setup recorded for removal, one record per line.
- The Settings > Apps entry, at
  `HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\<AppId>`. Under
  HKLM for all-users installs.
- Registry values, shortcuts (`%APPDATA%\Microsoft\Windows\Start Menu\Programs`)
  and file associations (`HKCU\Software\Classes\.ext`) the project defines.
- After uninstalling: that all of these are gone. Files that programs created
  at run time (a `[Run]` entry's output, say) are not setup's and stay.

Only one setup or uninstaller of an `AppId` runs at a time. A second silent
one waits for the first to finish. An interactive one says that setup is
already running and exits with code `1`. A test that leaves a setup window
open therefore blocks the next run until that window is closed.

`/NORUN` skips the post-install programs. Without it, a silent install starts
the checked `postinstall` entries (unless they have `skipifsilent`).

## Testing a web UI

A silent install never shows the web UI, unless the project has
`CustomUISilent=yes`: its page then decides, and may ask something
([webui.md](webui.md#silent-installs)). To test the page, start setup
normally and drive the page through the Chrome DevTools Protocol, which
WebView2 supports. Set this environment variable for the setup process:

```
WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS=--remote-debugging-port=9333
```

This works only for setups that run without administrator rights (per-user
installs, which is what tests should use anyway). An elevated setup ignores
the `WEBVIEW2_*` environment variables, because whoever can set them could
otherwise drive the page.

Then connect to `http://127.0.0.1:9333/json`, pick the target whose `url`
starts with `https://setup.local/`, open its `webSocketDebuggerUrl`, and send
`Runtime.evaluate` commands. With `awaitPromise: true` and
`returnByValue: true`, the page can be driven entirely with the `setup` API
(`setup.install`, `setup.finish`, `setup.close`, ...) and its results read
back. `Page.captureScreenshot` returns a PNG of the page. No mouse or keyboard
input is needed.

A complete PowerShell client:

```powershell
function Connect-Cdp([int]$Port, [int]$TimeoutSec = 30) {
    $deadline = (Get-Date).AddSeconds($TimeoutSec); $target = $null
    while (-not $target -and (Get-Date) -lt $deadline) {
        try { $target = Invoke-RestMethod "http://127.0.0.1:$Port/json" -TimeoutSec 2 |
              Where-Object { $_.type -eq 'page' -and $_.url -like 'https://setup.local/*' } | Select-Object -First 1 } catch { }
        if (-not $target) { Start-Sleep -Milliseconds 400 }
    }
    if (-not $target) { throw "no setup page on port $Port" }
    $ws = [System.Net.WebSockets.ClientWebSocket]::new()
    $ws.ConnectAsync([Uri]$target.webSocketDebuggerUrl, [Threading.CancellationToken]::None).Wait()
    [pscustomobject]@{ Ws = $ws; Id = 0 }
}

function Send-Cdp($c, [string]$Method, $Params = @{}) {
    $c.Id++; $id = $c.Id
    $bytes = [Text.Encoding]::UTF8.GetBytes((@{ id = $id; method = $Method; params = $Params } | ConvertTo-Json -Depth 10 -Compress))
    $c.Ws.SendAsync([ArraySegment[byte]]::new($bytes), 'Text', $true, [Threading.CancellationToken]::None).Wait()
    $buf = [byte[]]::new(1MB)
    while ($true) {
        $ms = [IO.MemoryStream]::new()
        do { $r = $c.Ws.ReceiveAsync([ArraySegment[byte]]::new($buf), [Threading.CancellationToken]::None).Result; $ms.Write($buf, 0, $r.Count) } while (-not $r.EndOfMessage)
        $msg = [Text.Encoding]::UTF8.GetString($ms.ToArray()) | ConvertFrom-Json -Depth 20
        if ($msg.id -eq $id) { return $msg }   # skip events
    }
}

# Evaluates JavaScript in the page (awaiting promises) and returns the value.
function Invoke-Js($c, [string]$Expr) {
    $r = Send-Cdp $c 'Runtime.evaluate' @{ expression = $Expr; awaitPromise = $true; returnByValue = $true }
    if ($r.result.exceptionDetails) { throw "JS error: $($r.result.exceptionDetails.exception.description)" }
    $r.result.result.value
}
```

A test run with it:

```powershell
# The DevTools variable is set only for this setup process, not for the session.
$psi = [Diagnostics.ProcessStartInfo]::new((Resolve-Path "Output\MyAppTestSetup.exe").Path, "/LOG=`"$scratch\web.log`"")
$psi.UseShellExecute = $false
$psi.Environment['WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS'] = '--remote-debugging-port=9333'
$p = [Diagnostics.Process]::Start($psi)
$c = Connect-Cdp 9333
# The page may still be loading: wait until the API is there.
while (-not (Invoke-Js $c "typeof setup !== 'undefined'")) { Start-Sleep -Milliseconds 200 }

Invoke-Js $c "JSON.stringify(setup.info)"                       # what the page sees
$dir = ("$scratch\app" | ConvertTo-Json)                        # a JavaScript string literal, quotes and \\ included
$done = Invoke-Js $c @"
new Promise(res => {
  setup.on('done', d => res(JSON.stringify(d)));
  setup.install({ dir: $dir }).then(r => { if (!r.ok) res(JSON.stringify(r)); });
})
"@
$done                                                           # { success, error, warnings, postInstall, ... }
$shot = Send-Cdp $c 'Page.captureScreenshot' @{ format = 'png' }
[IO.File]::WriteAllBytes("$scratch\finish.png", [Convert]::FromBase64String($shot.result.data))
Invoke-Js $c "setup.finish({ run: [] })" | Out-Null             # close without running anything
if (-not $p.WaitForExit(30000)) { Stop-Process -Id $p.Id -Force }  # a page that did not close: stop it by ID
```

Notes:

- Use a port that nothing else uses, and a different one if an earlier run may
  still be open.
- Calling the API directly tests the setup side. To test the page's own logic,
  evaluate what a click would do instead, such as
  `document.querySelector('#next').click()`.
- `setup.install` resolves as soon as installation has started. The result
  comes with the `done` event, as above.
- A page that never calls `setup.finish()` or `setup.close()` keeps setup
  running. Stop it at the end of a test by its process ID, as above, never by
  name: other setups may be running.
- `/WEBDEVTOOLS` enables F12 and the context menu for people. A script does
  not need it.
- `/LOG` also records each file the page loaded, `setup.log()` lines and
  script errors (`error: ...`).

The uninstaller's page works the same way: run `uninstall.exe` with the
environment variable set. The page runs in a temporary copy of the
uninstaller, which inherits the variable.

## Common mistakes

- **A `Check:` with commas or parentheses inside an argument.** Quote the
  argument: `Check: "not fileexists(""{pf32}\Vendor (x86)\a, b.exe"")"`.
  Inside a quoted value, `""` is a literal quote.
- **Post-install programs that depend on installed files.** Their `Check:` is
  evaluated after installation, so `fileexists({app}\x.exe)` works there.
- **`setup.exec('tool.exe')`** looks only in System32, the Windows folder and
  PATH. Use a full path for anything else: `{app}\tool.exe`, `{tmp}\x.exe`.
- **Writing settings from the page too early.** `setup.writeTextFile` and
  `setup.setRegistryValue` work only after a successful installation, in or
  after the `done` event.
- **All-users installs into an existing folder that has other files and that
  users can change.** These are refused. Use Program Files (`{autopf}`) or an
  empty folder.
- **A file both in the install folder and written by the app.** All-users
  installs cannot write to their own folder, just as in Program Files. Keep
  settings in `{autoappdata}` or `{localappdata}`.
