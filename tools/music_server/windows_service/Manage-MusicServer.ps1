[CmdletBinding()]
param([ValidateSet("Menu","Start","Stop","Status")][string]$Action="Menu")
$ErrorActionPreference="Stop"
$TaskNames=@("MusicServer-Startup","MusicServer-Wake","MusicServer-HealthCheck")
$ApiUrl="http://127.0.0.1:8765/api/v1/songs"
function Get-MusicServerProcesses {
 Get-CimInstance Win32_Process -Filter "Name = 'python.exe' OR Name = 'pythonw.exe'" |
 Where-Object { $_.CommandLine -and $_.CommandLine -match 'music_server\.py' -and $_.CommandLine -match '(^|\s)--port\s+8765(\s|$)' }
}
function Assert-Tasks {
 foreach($name in $TaskNames) {
  if(-not (Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue)) { throw "找不到原有计划任务 $name。为保护现有配置，脚本不会擅自创建它。" }
 }
}
function Show-Status {
 Write-Host "`n========== 小智音乐服务状态 ==========" -ForegroundColor Cyan
 foreach($name in $TaskNames) {
  $task=Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
  if($task) { $state=(Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue).State; Write-Host ("{0,-24} 启用={1,-5} 状态={2}" -f $name,[bool]$task.Settings.Enabled,$state) }
  else { Write-Host "$name : 不存在" -ForegroundColor Red }
 }
 $procs=@(Get-MusicServerProcesses); Write-Host "服务器进程数：$($procs.Count)"
 try { $r=Invoke-RestMethod -Uri $ApiUrl -TimeoutSec 5; Write-Host "API：正常；歌曲数：$(@($r.songs).Count)" -ForegroundColor Green }
 catch { Write-Host "API：不可访问" -ForegroundColor Yellow }
 Get-NetTCPConnection -LocalPort 8765 -State Listen -ErrorAction SilentlyContinue | Select-Object -First 1 LocalAddress,LocalPort,OwningProcess | Format-Table -AutoSize
}
function Start-Service {
 Assert-Tasks
 foreach($name in $TaskNames) { Enable-ScheduledTask -TaskName $name | Out-Null }
 Start-ScheduledTask -TaskName "MusicServer-Wake"
 $deadline=(Get-Date).AddSeconds(75)
 do {
  Start-Sleep -Seconds 3
  try { $r=Invoke-RestMethod -Uri $ApiUrl -TimeoutSec 5; Write-Host "音乐服务器启动成功，曲库 $(@($r.songs).Count) 首。" -ForegroundColor Green; return } catch {}
 } while((Get-Date) -lt $deadline)
 throw "已调用原有 MusicServer-Wake 任务，但 75 秒内 API 未就绪。运行状态查看可诊断。原任务触发条件和执行内容未改动。"
}
function Stop-Service {
 Assert-Tasks
 foreach($name in $TaskNames) {
  Disable-ScheduledTask -TaskName $name | Out-Null
  $running=Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
  if($running -and $running.State -eq "Running") { Stop-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue }
 }
 Start-Sleep -Seconds 2
 foreach($proc in @(Get-MusicServerProcesses)) { Stop-Process -Id $proc.ProcessId -Force -ErrorAction SilentlyContinue }
 $deadline=(Get-Date).AddSeconds(20)
 do { Start-Sleep -Milliseconds 500; $left=@(Get-MusicServerProcesses) } while($left.Count -gt 0 -and (Get-Date) -lt $deadline)
 if(@(Get-MusicServerProcesses).Count -gt 0) { throw "服务器进程未能完全退出。自动启动任务已禁用，避免服务自行重启。" }
 Write-Host "音乐服务器已关闭；三个计划任务仅被禁用，触发条件和执行内容均未改动。" -ForegroundColor Green
}
try {
 switch($Action) {
  "Start" { Start-Service }
  "Stop" { Stop-Service }
  "Status" { Show-Status }
  default {
   while($true) {
    Write-Host "`n========== 小智音乐服务器 ==========" -ForegroundColor Cyan
    Write-Host "1. 启动音乐服务"; Write-Host "2. 关闭音乐服务"; Write-Host "3. 查看服务状态"; Write-Host "0. 退出"
    $choice=Read-Host "请选择"
    switch($choice) {
     "1" { Start-Service; Read-Host "按回车继续" | Out-Null }
     "2" { Stop-Service; Read-Host "按回车继续" | Out-Null }
     "3" { Show-Status; Read-Host "按回车继续" | Out-Null }
     "0" { return }
     default { Write-Host "无效选项。" -ForegroundColor Yellow }
    }
   }
  }
 }
} catch { Write-Host "`n操作失败：$($_.Exception.Message)" -ForegroundColor Red; if($Action -eq "Menu"){Read-Host "按回车退出" | Out-Null}; exit 1 }
