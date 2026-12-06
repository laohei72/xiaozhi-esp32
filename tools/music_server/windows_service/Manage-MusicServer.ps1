[CmdletBinding()]
param(
    [ValidateSet("Menu", "Start", "Stop", "Status")]
    [string]$Action = "Menu"
)

$ErrorActionPreference = "Stop"
$TaskNames = @("MusicServer-Startup", "MusicServer-Wake", "MusicServer-HealthCheck")
$ApiUrl = "http://127.0.0.1:8765/api/v1/songs"

function Get-MusicServerProcesses {
    Get-CimInstance Win32_Process -Filter "Name = 'python.exe' OR Name = 'pythonw.exe'" |
        Where-Object {
            $_.CommandLine -and
            $_.CommandLine -match 'music_server\.py' -and
            $_.CommandLine -match '(^|\s)--port\s+8765(\s|$)'
        }
}

function Assert-Tasks {
    foreach ($name in $TaskNames) {
        if (-not (Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue)) {
            throw "找不到原有计划任务 $name。为保护现有配置，脚本不会擅自创建它。"
        }
    }
}

function Show-Status {
    Write-Host "`n========== 小智音乐服务状态 ==========" -ForegroundColor Cyan

    foreach ($name in $TaskNames) {
        $task = Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
        if ($task) {
            Write-Host ("{0,-24} 启用={1,-5} 状态={2}" -f $name, [bool]$task.Settings.Enabled, $task.State)
        }
        else {
            Write-Host "$name : 不存在" -ForegroundColor Red
        }
    }

    $processes = @(Get-MusicServerProcesses)
    Write-Host "服务器进程数：$($processes.Count)"

    try {
        $response = Invoke-RestMethod -Uri $ApiUrl -TimeoutSec 5
        Write-Host "API：正常；歌曲数：$(@($response.songs).Count)" -ForegroundColor Green
    }
    catch {
        Write-Host "API：不可访问" -ForegroundColor Yellow
    }

    Get-NetTCPConnection -LocalPort 8765 -State Listen -ErrorAction SilentlyContinue |
        Select-Object -First 1 LocalAddress, LocalPort, OwningProcess |
        Format-Table -AutoSize
}

function Start-MusicServer {
    Assert-Tasks

    foreach ($name in $TaskNames) {
        Enable-ScheduledTask -TaskName $name | Out-Null
    }

    Start-ScheduledTask -TaskName "MusicServer-Wake"
    $deadline = (Get-Date).AddSeconds(75)

    do {
        Start-Sleep -Seconds 3
        try {
            $response = Invoke-RestMethod -Uri $ApiUrl -TimeoutSec 5
            Write-Host "音乐服务器启动成功，曲库 $(@($response.songs).Count) 首。" -ForegroundColor Green
            return
        }
        catch {
        }
    } while ((Get-Date) -lt $deadline)

    throw "已调用原有 MusicServer-Wake 任务，但 75 秒内 API 未就绪。请查看服务状态。原任务触发条件和执行内容未改动。"
}

function Stop-MusicServer {
    Assert-Tasks

    foreach ($name in $TaskNames) {
        Disable-ScheduledTask -TaskName $name | Out-Null
        $task = Get-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
        if ($task -and $task.State -eq "Running") {
            Stop-ScheduledTask -TaskName $name -ErrorAction SilentlyContinue
        }
    }

    Start-Sleep -Seconds 2

    foreach ($process in @(Get-MusicServerProcesses)) {
        Stop-Process -Id $process.ProcessId -Force -ErrorAction SilentlyContinue
    }

    $deadline = (Get-Date).AddSeconds(20)
    do {
        Start-Sleep -Milliseconds 500
        $remaining = @(Get-MusicServerProcesses)
    } while ($remaining.Count -gt 0 -and (Get-Date) -lt $deadline)

    if (@(Get-MusicServerProcesses).Count -gt 0) {
        throw "服务器进程未能完全退出。自动启动任务已禁用，避免服务自行重启。"
    }

    Write-Host "音乐服务器已关闭；三个计划任务仅被禁用，触发条件和执行内容均未改动。" -ForegroundColor Green
}

try {
    switch ($Action) {
        "Start" {
            Start-MusicServer
            Read-Host "操作完成。按回车关闭窗口" | Out-Null
        }
        "Stop" {
            Stop-MusicServer
            Read-Host "操作完成。按回车关闭窗口" | Out-Null
        }
        "Status" {
            Show-Status
            Read-Host "状态查看完成。按回车关闭窗口" | Out-Null
        }
        default {
            while ($true) {
                Write-Host "`n========== 小智音乐服务器 ==========" -ForegroundColor Cyan
                Write-Host "1. 启动音乐服务"
                Write-Host "2. 关闭音乐服务"
                Write-Host "3. 查看服务状态"
                Write-Host "0. 退出"

                $choice = Read-Host "请选择"
                switch ($choice) {
                    "1" {
                        Start-MusicServer
                        Read-Host "按回车继续" | Out-Null
                    }
                    "2" {
                        Stop-MusicServer
                        Read-Host "按回车继续" | Out-Null
                    }
                    "3" {
                        Show-Status
                        Read-Host "按回车继续" | Out-Null
                    }
                    "0" {
                        return
                    }
                    default {
                        Write-Host "无效选项。" -ForegroundColor Yellow
                    }
                }
            }
        }
    }
}
catch {
    Write-Host "`n操作失败：$($_.Exception.Message)" -ForegroundColor Red
    Read-Host "请记录上面的错误信息，然后按回车关闭窗口" | Out-Null
    exit 1
}
