@echo off
rem install.bat - installs or updates Code Three, a patch for Need for Speed: Hot Pursuit (2010). "install.bat /uninstall" removes it.
setlocal
title Code Three, a patch for Need for Speed: Hot Pursuit (2010)
if not exist "%~dp0install.ps1" (
  echo Unpack the whole zip first, then run install.bat from the unpacked folder.
  pause
  exit /b 1
)
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0install.ps1" %*
set RC=%ERRORLEVEL%
echo.
pause
exit /b %RC%
