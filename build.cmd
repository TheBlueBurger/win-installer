@echo off
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo Visual Studio not found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

if not exist build mkdir build
set CFLAGS=/nologo /O2 /MT /EHsc /W4 /std:c++17 /Fobuild\
rem DLLs that are not KnownDLLs load only after wWinMain has limited the DLL search
rem to System32, so a DLL planted next to an exe (in Downloads, say) is never used.
set SAFEDLL=/DEPENDENTLOADFLAG:0x800 /DELAYLOAD:cabinet.dll /DELAYLOAD:bcrypt.dll

rem WebView2 SDK (headers + static loader) for the optional web UI
set "WV2=deps\webview2\build\native"
set "WV2VER=1.0.2903.40"
if not exist "%WV2%\include\WebView2.h" (
    echo Downloading WebView2 SDK %WV2VER%
    if not exist deps\webview2 mkdir deps\webview2
    curl.exe -sSfL -o deps\webview2\webview2.nupkg https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/%WV2VER% || exit /b 1
    tar -xf deps\webview2\webview2.nupkg -C deps\webview2 build/native/include build/native/x64/WebView2LoaderStatic.lib LICENSE.txt || exit /b 1
)

if not exist builder.ico powershell -NoProfile -ExecutionPolicy Bypass -File tools\make-icon.ps1 || exit /b 1

echo [1/7] Building installer runtimes (stub.exe with web UI, stub_lite.exe classic only)
rc /nologo /fo build\stub.res stub.rc || exit /b 1
cl %CFLAGS% /I"%WV2%\include" stub.cpp build\stub.res /Fe:build\stub.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO /LIBPATH:"%WV2%\x64" %SAFEDLL% /DELAYLOAD:comctl32.dll /DELAYLOAD:version.dll /DELAYLOAD:msimg32.dll /DELAYLOAD:dwmapi.dll || exit /b 1
cl %CFLAGS% stub_lite.cpp build\stub.res /Fe:build\stub_lite.exe /link /SUBSYSTEM:WINDOWS /MANIFEST:NO %SAFEDLL% /DELAYLOAD:comctl32.dll /DELAYLOAD:version.dll /DELAYLOAD:msimg32.dll || exit /b 1

echo [2/7] Building SetupBuilderCmd.exe (command line)
rc /nologo /fo build\builder_cli.res builder_cli.rc || exit /b 1
cl %CFLAGS% builder_cli.cpp buildcore.cpp build\builder_cli.res /Fe:SetupBuilderCmd.exe /link %SAFEDLL% delayimp.lib /SUBSYSTEM:CONSOLE /MANIFEST:EMBED /MANIFESTUAC:"level='asInvoker'" || exit /b 1

echo [3/7] Building SetupBuilder.exe (GUI)
rc /nologo /fo build\builder_gui.res builder_gui.rc || exit /b 1
cl %CFLAGS% builder_gui.cpp buildcore.cpp build\builder_gui.res /Fe:SetupBuilder.exe /link %SAFEDLL% /DELAYLOAD:comctl32.dll /DELAYLOAD:uxtheme.dll delayimp.lib /SUBSYSTEM:WINDOWS /MANIFEST:NO || exit /b 1

echo [4/7] Building example application
cl /nologo /O2 /MT /EHsc example\src\counter.cpp /Fobuild\ /Fe:example\app\Counter.exe /link /SUBSYSTEM:WINDOWS || exit /b 1

echo [5/7] Building example installer (classic wizard)
.\SetupBuilderCmd.exe example\Counter.setup /Q || exit /b 1

echo [6/7] Building example installer (web UI)
.\SetupBuilderCmd.exe example\CounterWeb.setup /Q || exit /b 1

echo [7/7] Building the SetupBuilder installer
.\SetupBuilderCmd.exe dist\SetupBuilder.setup || exit /b 1
