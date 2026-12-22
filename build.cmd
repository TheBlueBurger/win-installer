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

rem WebView2 SDK (headers + static loader) for the optional web UI: a pinned
rem version, checked against its SHA-256. Change both together.
set "WV2=deps\webview2\build\native"
set "WV2VER=1.0.2903.40"
set "WV2SHA=EF128016DD1E51C59178C827ED5B8AA3322C57AFA8675D930F8109505542AD74"
if not exist "%WV2%\include\WebView2.h" (
    echo Downloading WebView2 SDK %WV2VER%
    if not exist deps\webview2 mkdir deps\webview2
    curl.exe -sSfL -o deps\webview2\webview2.nupkg https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/%WV2VER% || goto :failed
    certutil -hashfile deps\webview2\webview2.nupkg SHA256 | findstr /i /x "%WV2SHA%" >nul || goto :badwv2
    tar -xf deps\webview2\webview2.nupkg -C deps\webview2 build/native/include build/native/x64/WebView2LoaderStatic.lib LICENSE.txt || goto :failed
)

rem LZMA SDK (Compression=lzma2, public domain): the C sources of a pinned
rem release, checked against its SHA-256. tar.exe reads .7z archives.
set "LZMAVER=2601"
set "LZMASHA=B860F17F9DF3C0524DD2EF2C639AB5E43AD0006B77B8F7BB6D191BF528536885"
set "LZMA=deps\lzma-%LZMAVER%\C"
if not exist "%LZMA%\Lzma2Dec.h" (
    echo Downloading LZMA SDK %LZMAVER%
    if not exist deps\lzma-%LZMAVER% mkdir deps\lzma-%LZMAVER%
    curl.exe -sSfL -o deps\lzma.7z https://www.7-zip.org/a/lzma%LZMAVER%.7z || goto :failed
    certutil -hashfile deps\lzma.7z SHA256 | findstr /i /x "%LZMASHA%" >nul || goto :badlzma
    tar -xf deps\lzma.7z -C deps\lzma-%LZMAVER% C DOC || goto :failed
    del deps\lzma.7z
)
rem Two static libraries:
rem  - lzma_dec: the LZMA2 decoder and x86 filter for the setup runtime (about 13 KB)
rem  - lzma_full: encoder (match finder on a second thread), decoder and x86 filter for the builder
if not exist build\lzma%LZMAVER%x_dec mkdir build\lzma%LZMAVER%x_dec
if not exist build\lzma%LZMAVER%x_full mkdir build\lzma%LZMAVER%x_full
if not exist build\lzma%LZMAVER%x_dec.lib (
    cl /nologo /c /O2 /Gy /Gw /MT /Fobuild\lzma%LZMAVER%x_dec\ %LZMA%\LzmaDec.c %LZMA%\Lzma2Dec.c %LZMA%\Bra86.c >nul || goto :failed
    lib /nologo /out:build\lzma%LZMAVER%x_dec.lib build\lzma%LZMAVER%x_dec\*.obj || goto :failed
)
if not exist build\lzma%LZMAVER%x_full.lib (
    cl /nologo /c /O2 /Gy /Gw /MT /Fobuild\lzma%LZMAVER%x_full\ %LZMA%\Alloc.c %LZMA%\CpuArch.c %LZMA%\LzFind.c %LZMA%\LzFindMt.c %LZMA%\LzFindOpt.c %LZMA%\LzmaEnc.c %LZMA%\Lzma2Enc.c %LZMA%\MtCoder.c %LZMA%\MtDec.c %LZMA%\7zStream.c %LZMA%\Threads.c %LZMA%\LzmaDec.c %LZMA%\Lzma2Dec.c %LZMA%\Bra86.c >nul || goto :failed
    lib /nologo /out:build\lzma%LZMAVER%x_full.lib build\lzma%LZMAVER%x_full\*.obj || goto :failed
)

if not exist builder.ico powershell -NoProfile -ExecutionPolicy Bypass -File tools\make-icon.ps1 || exit /b 1

echo [1/7] Building installer runtimes (with and without web UI; uninstaller variants without the decoder)
rc /nologo /fo build\stub.res stub.rc || exit /b 1
rem The runtimes are built for size (/O1; the decoder and the hashing are fast
rem anyway) and use the C runtime that is part of Windows 10 and later (ucrtbase.dll,
rem through its api-ms-win-crt API sets) instead of a static copy of it.
set STUBCFLAGS=/nologo /O1 /Gy /Gw /MT /EHsc /W4 /std:c++17 /Fobuild\
set "STUBLINK=/SUBSYSTEM:WINDOWS /MANIFEST:NO /OPT:REF /OPT:ICF /NODEFAULTLIB:libucrt.lib /DEFAULTLIB:ucrt.lib %SAFEDLL% /DELAYLOAD:comctl32.dll /DELAYLOAD:version.dll /DELAYLOAD:msimg32.dll /DELAYLOAD:rstrtmgr.dll"
cl %STUBCFLAGS% /I"%LZMA%" /I"%WV2%\include" stub.cpp build\stub.res build\lzma%LZMAVER%x_dec.lib /Fe:build\stub.exe /link %STUBLINK% /LIBPATH:"%WV2%\x64" /DELAYLOAD:dwmapi.dll || exit /b 1
cl %STUBCFLAGS% /I"%LZMA%" stub_lite.cpp build\stub.res build\lzma%LZMAVER%x_dec.lib /Fe:build\stub_lite.exe /link %STUBLINK% || exit /b 1
cl %STUBCFLAGS% /DSB_NO_DECODER /I"%WV2%\include" stub.cpp build\stub.res /Fe:build\unstub.exe /link %STUBLINK% /LIBPATH:"%WV2%\x64" /DELAYLOAD:dwmapi.dll || exit /b 1
cl %STUBCFLAGS% /DSB_NO_DECODER stub_lite.cpp build\stub.res /Fe:build\unstub_lite.exe /link %STUBLINK% || exit /b 1

echo [2/7] Building SetupBuilderCmd.exe (command line)
rc /nologo /fo build\builder_cli.res builder_cli.rc || exit /b 1
cl %CFLAGS% /I"%LZMA%" builder_cli.cpp buildcore.cpp build\builder_cli.res build\lzma%LZMAVER%x_full.lib /Fe:SetupBuilderCmd.exe /link %SAFEDLL% delayimp.lib /SUBSYSTEM:CONSOLE /MANIFEST:EMBED /MANIFESTUAC:"level='asInvoker'" || exit /b 1

echo [3/7] Building SetupBuilder.exe (GUI)
rc /nologo /fo build\builder_gui.res builder_gui.rc || exit /b 1
cl %CFLAGS% /I"%LZMA%" builder_gui.cpp buildcore.cpp build\builder_gui.res build\lzma%LZMAVER%x_full.lib /Fe:SetupBuilder.exe /link %SAFEDLL% /DELAYLOAD:comctl32.dll /DELAYLOAD:uxtheme.dll delayimp.lib /SUBSYSTEM:WINDOWS /MANIFEST:NO || exit /b 1

echo [4/7] Building example application
cl /nologo /O2 /MT /EHsc example\src\counter.cpp /Fobuild\ /Fe:example\app\Counter.exe /link /SUBSYSTEM:WINDOWS || exit /b 1

echo [5/7] Building example installer (classic wizard)
.\SetupBuilderCmd.exe example\Counter.setup /Q || exit /b 1

echo [6/7] Building example installer (web UI)
.\SetupBuilderCmd.exe example\CounterWeb.setup /Q || exit /b 1

echo [7/7] Building the SetupBuilder installer
.\SetupBuilderCmd.exe dist\SetupBuilder.setup || exit /b 1
exit /b 0

rem Labels, because "exit /b 1" inside an if block can still end with exit code 0.
:badwv2
echo WebView2 SDK download has the wrong SHA-256
exit /b 1
:badlzma
echo LZMA SDK download has the wrong SHA-256
:failed
exit /b 1
