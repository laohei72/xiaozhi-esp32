@echo off
chcp 65001 >nul
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\music_index\install_desktop_shortcut.ps1"
if errorlevel 1 (
  echo.
  echo 创建快捷方式失败。
)
pause
