[CmdletBinding()]
param()

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$manager = Join-Path $scriptDir "Manage-MusicServer.ps1"
$tasks = @(
    "MusicServer-Startup",
    "MusicServer-Wake",
    "MusicServer-HealthCheck"
)

if (-not (Test-Path -LiteralPath $manager)) {
    throw "缺少管理脚本：$manager"
}

foreach ($taskName in $tasks) {
    $task = Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    if ($null -eq $task) {
        throw "缺少原有计划任务：$taskName。安装程序不会擅自创建或重写任务。"
    }
}

$python = "D:\Python311\python.exe"
$ffmpeg = "C:\ffmpeg\ffmpeg.exe"
$music = "D:\Music"
$serverDir = Split-Path -Parent $scriptDir
$server = Join-Path $serverDir "music_server.py"
$cache = "D:\project\doubaoreminder\xiaozhi-esp32\.xiaozhi_music_cache"

$requiredPaths = @($python, $ffmpeg, $music, $server)
foreach ($requiredPath in $requiredPaths) {
    if (-not (Test-Path -LiteralPath $requiredPath)) {
        throw "环境检查失败，路径不存在：$requiredPath"
    }
}

$desktop = [Environment]::GetFolderPath("Desktop")
$wsh = New-Object -ComObject WScript.Shell

function New-MusicServerShortcut {
    param(
        [Parameter(Mandatory = $true)]
        [string]$Name,

        [Parameter(Mandatory = $true)]
        [string]$Action,

        [Parameter(Mandatory = $true)]
        [string]$ManagerPath,

        [Parameter(Mandatory = $true)]
        [string]$WorkingDirectory,

        [Parameter(Mandatory = $true)]
        $Shell
    )

    $shortcutPath = Join-Path $desktop ($Name + ".lnk")
    $shortcut = $Shell.CreateShortcut($shortcutPath)
    $shortcut.TargetPath = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $shortcut.Arguments = '-NoProfile -ExecutionPolicy Bypass -File "' + $ManagerPath + '" -Action ' + $Action
    $shortcut.WorkingDirectory = $WorkingDirectory
    $shortcut.Description = "小智局域网音乐服务器管理"
    $shortcut.IconLocation = "$env:SystemRoot\System32\shell32.dll,137"
    $shortcut.Save()
}

New-MusicServerShortcut -Name "小智音乐服务管理" -Action "Menu" -ManagerPath $manager -WorkingDirectory $scriptDir -Shell $wsh
New-MusicServerShortcut -Name "启动小智音乐服务" -Action "Start" -ManagerPath $manager -WorkingDirectory $scriptDir -Shell $wsh
New-MusicServerShortcut -Name "关闭小智音乐服务" -Action "Stop" -ManagerPath $manager -WorkingDirectory $scriptDir -Shell $wsh
New-MusicServerShortcut -Name "查看小智音乐服务状态" -Action "Status" -ManagerPath $manager -WorkingDirectory $scriptDir -Shell $wsh

Write-Host ""
Write-Host "部署完成。" -ForegroundColor Green
Write-Host "桌面已创建管理、启动、关闭、状态四个快捷方式。"
Write-Host "Python：$python"
Write-Host "FFmpeg：$ffmpeg"
Write-Host "音乐目录：$music"
Write-Host "PCM缓存：$cache"
Write-Host "三个计划任务的触发条件、执行内容和参数未作任何修改。"
Write-Host "安装程序没有启动、关闭或刷新音乐服务。"

Read-Host "按回车退出" | Out-Null
