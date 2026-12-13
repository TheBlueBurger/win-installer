# Builds Output\<name>_<version>_x64-setup.exe, and latest.json when there is a signing key.
#   cd src-tauri\..                       (your Tauri project)
#   npm run tauri build -- --no-bundle
#   .\installer\build.ps1 -Exe src-tauri\target\release\myapp.exe -BaseUrl https://example.com/download
param(
    [Parameter(Mandatory)][string]$Exe,
    [string]$BaseUrl,      # where the setup will be downloaded from; writes latest.json
    [string]$Merge,        # an existing latest.json of this version, whose other entries are kept
    [string]$Notes = '',
    [string]$SetupBuilder = "$env:LOCALAPPDATA\Programs\SetupBuilder\SetupBuilderCmd.exe"
)
$ErrorActionPreference = 'Stop'
$project = Join-Path $PSScriptRoot 'App.setup'
$text = [IO.File]::ReadAllText($project)
$name = [regex]::Match($text, '(?m)^AppName=([^\r\n]+)').Groups[1].Value.Trim()

# The app, under the name that App.setup expects.
$source = [regex]::Match($text, '(?m)^Source: "(bin\\[^"]+\.exe)"').Groups[1].Value
New-Item -ItemType Directory -Force (Join-Path $PSScriptRoot 'bin') | Out-Null
Copy-Item $Exe (Join-Path $PSScriptRoot $source) -Force

# The setup has the app's version.
$version = (Get-Item $Exe).VersionInfo.ProductVersion
if ($version -notmatch '^\d+\.\d+\.\d+') { throw "The app has no usable version ('$version')." }
[IO.File]::WriteAllText($project, [regex]::Replace($text, '(?m)^AppVersion=[^\r\n]*', "AppVersion=$version"))

$file = "$($name -replace '\s', '')_${version}_x64-setup.exe"
$out = Join-Path $PSScriptRoot "Output\$file"
& $SetupBuilder $project "/O$out"
if ($LASTEXITCODE) { throw "SetupBuilder failed ($LASTEXITCODE)" }
if (-not $BaseUrl) { return }

# Signed with the updater's key: TAURI_SIGNING_PRIVATE_KEY (or _PATH), and TAURI_SIGNING_PRIVATE_KEY_PASSWORD.
npx --yes '@tauri-apps/cli@2' signer sign $out
if ($LASTEXITCODE) { throw 'Signing the update failed.' }
$entry = [ordered]@{ signature = [IO.File]::ReadAllText("$out.sig").Trim(); url = "$($BaseUrl.TrimEnd('/'))/$file" }
$latest = [ordered]@{ version = $version; notes = $Notes; pub_date = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ'); platforms = [ordered]@{} }
if ($Merge) {  # keep what is there, such as the entries for macOS and Linux
    $old = Get-Content $Merge -Raw | ConvertFrom-Json -AsHashtable
    if ($old.version -ne $version) { throw "$Merge is for version $($old.version), but the app is $version." }
    if (-not $Notes) { $latest.notes = $old.notes }
    foreach ($k in $old.platforms.Keys) { $latest.platforms[$k] = $old.platforms[$k] }
}
# copies from this setup, from Tauri's setup.exe, and from Tauri's MSI
foreach ($k in 'windows-x86_64', 'windows-x86_64-nsis', 'windows-x86_64-msi') { $latest.platforms[$k] = $entry }
$latest | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $PSScriptRoot 'Output\latest.json') -Encoding utf8
Write-Host "Output\latest.json ready"
