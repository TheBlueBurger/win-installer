@echo off
rem Removes the .setup association created by associate.cmd, but leaves .setup
rem alone if another program has taken it over since.
setlocal
reg delete "HKCU\Software\Classes\SetupBuilder.Project" /f >nul 2>&1
reg query "HKCU\Software\Classes\.setup" /ve 2>nul | find /i "SetupBuilder.Project" >nul && reg delete "HKCU\Software\Classes\.setup" /f >nul 2>&1
exit /b 0
