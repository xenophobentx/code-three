@echo off
rem uninstall.bat - removes Code Three, a patch for Need for Speed: Hot Pursuit (2010) (same as "install.bat /uninstall").
setlocal
title Code Three, a patch for Need for Speed: Hot Pursuit (2010)
if not exist "%~dp0install.ps1" (
  echo Unpack the whole zip first, then run uninstall.bat from the unpacked folder.
  pause
  exit /b 1
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" /uninstall
set RC=%ERRORLEVEL%
echo.
pause
exit /b %RC%
