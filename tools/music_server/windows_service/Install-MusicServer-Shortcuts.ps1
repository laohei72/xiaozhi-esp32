[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$manager = Join-Path $scriptDir "Manage-MusicServer.ps1"
$taskNames = @("MusicServer-Startup", "MusicServer-Wake", "MusicServer-HealthCheck")

if (-not (Test-Path -LiteralPath $manager)) {
    throw "Required manager script is missing: $manager"
}

foreach ($taskName in $taskNames) {
    $scheduledTask = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    if ($null -eq $scheduledTask) {
        throw "Required existing scheduled task is missing: $taskName. No tasks will be created or modified."
    }
}

$python = "D:\Python311\python.exe"
$ffmpeg = "C:\ffmpeg\ffmpeg.exe"
$music = "D:\Music"
$serverDir = Split-Path -Parent $scriptDir
$server = Join-Path $serverDir "music_server.py"
$cache = "D:\project\doubaoreminder\xiaozhi-esp32\.xiaozhi_music_cache"

foreach ($requiredPath in @($python, $ffmpeg, $music, $server)) {
    if (-not (Test-Path -LiteralPath $requiredPath)) {
        throw "Required path does not exist: $requiredPath"
    }
}

$desktop = [Environment]::GetFolderPath("Desktop")
$wsh = New-Object -ComObject WScript.Shell

function Get-ShortcutLabel {
    param([string]$Base64Text)
    return [System.Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($Base64Text))
}

function New-MusicServerShortcut {
    param(
        [string]$Name,
        [string]$Action,
        [string]$ManagerPath,
        [string]$WorkingDirectory,
        $WshObject
    )

    $shortcutPath = Join-Path $desktop ($Name + ".lnk")
    $shortcut = $WshObject.CreateShortcut($shortcutPath)
    $shortcut.TargetPath = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $shortcut.Arguments = '-NoProfile -ExecutionPolicy Bypass -File "' + $ManagerPath + '" -Action ' + $Action
    $shortcut.WorkingDirectory = $WorkingDirectory
    $shortcut.Description = "Xiaozhi music server management"
    $shortcut.IconLocation = "$env:SystemRoot\System32\shell32.dll,137"
    $shortcut.Save()
}

New-MusicServerShortcut -Name (Get-ShortcutLabel "5bCP5p2w6Z2i6Zmp5pyN5Yqh566h55CG") -Action "Menu" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name (Get-ShortcutLabel "5bCP5p2w6Z2i6Zmp5pyN5Yqh5py65Yqh5bqU") -Action "Start" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name (Get-ShortcutLabel "5bCP5p2w6Z2i6Zmp5pyN5Yqh5YWz6Z2i") -Action "Stop" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name (Get-ShortcutLabel "5bCP5p2w6Z2i6Zmp5pyN5Yqh5o6l5Lu25py65bqU") -Action "Status" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh

Write-Host ""
Write-Host "Deployment completed." -ForegroundColor Green
Write-Host "Four desktop shortcuts were created: menu, start, stop, and status."
Write-Host "Python: $python"
Write-Host "FFmpeg: $ffmpeg"
Write-Host "Music directory: $music"
Write-Host "PCM cache: $cache"
Write-Host "Existing scheduled task triggers, actions, and arguments were not changed."
Write-Host "The installer did not start, stop, or refresh the music server."

Read-Host "Press Enter to exit" | Out-Null
