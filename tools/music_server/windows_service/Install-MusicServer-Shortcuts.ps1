[CmdletBinding()]
param()
$ErrorActionPreference="Stop"
$scriptDir=Split-Path -Parent $MyInvocation.MyCommand.Path
$manager=Join-Path $scriptDir "Manage-MusicServer.ps1"
$tasks=@("MusicServer-Startup","MusicServer-Wake","MusicServer-HealthCheck")
if(-not (Test-Path $manager)){throw "缺少管理脚本：$manager"}
foreach($name in $tasks){if(-not (Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue)){throw "缺少原有计划任务：$name。安装程序不会擅自创建或重写任务。"}}
$python="D:\Python311\python.exe"; $ffmpeg="C:\ffmpeg\ffmpeg.exe"; $music="D:\Music"
$server=Join-Path (Split-Path -Parent $scriptDir) "music_server.py"
$cache="D:\project\doubaoreminder\xiaozhi-esp32\.xiaozhi_music_cache"
foreach($path in @($python,$ffmpeg,$music,$server)){if(-not (Test-Path $path)){throw "环境检查失败，路径不存在：$path"}}
$desktop=[Environment]::GetFolderPath("Desktop"); $wsh=New-Object -ComObject WScript.Shell
function New-Shortcut([string]$name,[string]$argument){
 $lnk=$wsh.CreateShortcut((Join-Path $desktop ($name+".lnk")))
 $lnk.TargetPath="$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe"
 $lnk.Arguments="-NoProfile -ExecutionPolicy Bypass -File `"$manager`" -Action $argument"
 $lnk.WorkingDirectory=$scriptDir; $lnk.Description="小智局域网音乐服务器管理"
 $lnk.IconLocation="$env:SystemRoot\System32\shell32.dll,137"; $lnk.Save()
}
New-Shortcut "小智音乐服务管理" "Menu"
New-Shortcut "启动小智音乐服务" "Start"
New-Shortcut "关闭小智音乐服务" "Stop"
New-Shortcut "查看小智音乐服务状态" "Status"
Write-Host "`n部署完成。" -ForegroundColor Green
Write-Host "桌面已创建管理、启动、关闭、状态四个快捷方式。"
Write-Host "Python：$python"; Write-Host "FFmpeg：$ffmpeg"; Write-Host "音乐目录：$music"; Write-Host "PCM缓存：$cache"
Write-Host "三个计划任务的触发条件、执行内容和参数未作任何修改。"
Write-Host "安装程序没有启动、关闭或刷新音乐服务。"
Read-Host "按回车退出" | Out-Null
