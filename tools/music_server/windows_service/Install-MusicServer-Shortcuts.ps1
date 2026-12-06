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
    $shortcut.Arguments = '-NoExit -NoProfile -ExecutionPolicy Bypass -File "' + $ManagerPath + '" -Action ' + $Action
    $shortcut.WorkingDirectory = $WorkingDirectory
    $shortcut.Description = "Xiaozhi music server management"
    $shortcut.IconLocation = "$env:SystemRoot\System32\shell32.dll,137"
    $shortcut.Save()
}

New-MusicServerShortcut -Name "Xiaozhi Music Server Manager" -Action "Menu" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name "Start Xiaozhi Music Server" -Action "Start" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name "Stop Xiaozhi Music Server" -Action "Stop" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh
New-MusicServerShortcut -Name "Xiaozhi Music Server Status" -Action "Status" -ManagerPath $manager -WorkingDirectory $scriptDir -WshObject $wsh

Write-Host ""
Write-Host "Deployment completed." -ForegroundColor Green
Write-Host "Four desktop shortcuts were created: manager, start, stop, and status."
Write-Host "PowerShell windows will remain open after each shortcut action."
Write-Host "Python: $python"
Write-Host "FFmpeg: $ffmpeg"
Write-Host "Music directory: $music"
Write-Host "PCM cache: $cache"
Write-Host "Existing scheduled task triggers, actions, and arguments were not changed."
Write-Host "The installer did not start, stop, or refresh the music server."

Read-Host "Press Enter to exit" | Out-Null
