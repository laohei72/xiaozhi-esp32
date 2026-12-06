@echo off
chcp 65001 >nul
set "SCRIPT_DIR=%~dp0"
powershell.exe -NoLogo -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT_DIR%Install-MusicServer-Shortcuts.ps1"
if errorlevel 1 (
  echo.
  echo Deployment failed. Please read the error above.
  pause
)
