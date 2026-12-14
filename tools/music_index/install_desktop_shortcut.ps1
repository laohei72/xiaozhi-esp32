$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$UpdateScript = Join-Path $PSScriptRoot "update_tf_music_index.ps1"
$Desktop = [Environment]::GetFolderPath("Desktop")
$ShortcutPath = Join-Path $Desktop "更新小智TF卡歌曲索引.lnk"
$PowerShellExe = Join-Path $PSHOME "powershell.exe"

if (-not (Test-Path -LiteralPath $UpdateScript -PathType Leaf)) {
    throw "找不到一键更新脚本：$UpdateScript"
}
$Shell = New-Object -ComObject WScript.Shell
$Shortcut = $Shell.CreateShortcut($ShortcutPath)
$Shortcut.TargetPath = $PowerShellExe
$Shortcut.Arguments = '-NoProfile -ExecutionPolicy Bypass -File "' + $UpdateScript + '"'
$Shortcut.WorkingDirectory = $RepoRoot
$Shortcut.Description = "扫描 E 盘 TF 卡歌曲，生成目录映射并自动导入 ESP32"
$Shortcut.IconLocation = "$PowerShellExe,0"
$Shortcut.Save()
Write-Host ""
Write-Host "桌面快捷方式已创建：" -ForegroundColor Green
Write-Host $ShortcutPath
Write-Host ""
