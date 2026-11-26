@echo off
rem Opens .setup project files with SetupBuilder (current user only).
setlocal
set "EXE=%~dp0..\SetupBuilder.exe"
for %%I in ("%EXE%") do set "EXE=%%~fI"
reg add "HKCU\Software\Classes\.setup" /ve /d "SetupBuilder.Project" /f >nul
reg add "HKCU\Software\Classes\SetupBuilder.Project" /ve /d "SetupBuilder Project" /f >nul
reg add "HKCU\Software\Classes\SetupBuilder.Project\DefaultIcon" /ve /d "\"%EXE%\",0" /f >nul
reg add "HKCU\Software\Classes\SetupBuilder.Project\shell\open\command" /ve /d "\"%EXE%\" \"%%1\"" /f >nul
