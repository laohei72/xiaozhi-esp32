$ErrorActionPreference = "Stop"
$MusicRoot = "E:\"
$Esp32Ip = "192.168.3.183"
$UploadUrl = "http://" + $Esp32Ip + ":8080/music-index/upload"
$IndexPath = Join-Path $PSScriptRoot "song_index.json"
$GeneratorPath = Join-Path $PSScriptRoot "generate_index.py"
$RepoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)

function Stop-WithMessage([string]$Message) {
    Write-Host ""
    Write-Host $Message -ForegroundColor Red
    Write-Host ""
    Read-Host "按回车键关闭窗口"
    exit 1
}

Write-Host "========================================" -ForegroundColor Cyan
Write-Host "       小智 TF 卡歌曲索引一键更新" -ForegroundColor Cyan
Write-Host "========================================" -ForegroundColor Cyan
Write-Host "TF卡目录：$MusicRoot"
Write-Host "ESP32地址：$Esp32Ip"
Write-Host ""

if (-not (Test-Path -LiteralPath $MusicRoot -PathType Container)) {
    Stop-WithMessage "没有找到 TF 卡目录 $MusicRoot。请确认 TF 卡已插入，并且盘符仍为 E:。"
}
if (-not (Test-Path -LiteralPath $GeneratorPath -PathType Leaf)) {
    Stop-WithMessage "没有找到索引生成程序：$GeneratorPath"
}

$Python = "D:\Python311\python.exe"
if (-not (Test-Path -LiteralPath $Python -PathType Leaf)) {
    $PythonCommand = Get-Command python -ErrorAction SilentlyContinue
    if ($null -eq $PythonCommand) {
        Stop-WithMessage "没有找到 Python。请确认 D:\Python311\python.exe 或系统 PATH 中的 python 可用。"
    }
    $Python = $PythonCommand.Source
}

Write-Host "[1/3] 正在扫描 TF 卡并重新生成目录映射..." -ForegroundColor Yellow
Push-Location $RepoRoot
try {
    & $Python $GeneratorPath --root $MusicRoot --output $IndexPath
    if ($LASTEXITCODE -ne 0) {
        Stop-WithMessage "索引生成失败。请按提示修正目录或文件命名；旧索引文件不会被覆盖。"
    }
}
finally {
    Pop-Location
}

try {
    $Index = Get-Content -LiteralPath $IndexPath -Raw -Encoding UTF8 | ConvertFrom-Json
    $LocalSongCount = [int]$Index.song_count
}
catch {
    Stop-WithMessage "索引文件生成后无法读取或解析：$($_.Exception.Message)"
}
if ($LocalSongCount -le 0) {
    Stop-WithMessage "索引中没有歌曲，已取消上传，避免用空索引覆盖 ESP32 当前目录映射。"
}

Write-Host ""
Write-Host "[2/3] 正在连接 ESP32 并自动导入 $LocalSongCount 首歌曲..." -ForegroundColor Yellow
try {
    $Response = Invoke-RestMethod -Uri $UploadUrl -Method Post -InFile $IndexPath -ContentType "application/json" -TimeoutSec 90
}
catch {
    $detail = $_.Exception.Message
    if ($_.Exception.Response) {
        try {
            $reader = New-Object System.IO.StreamReader($_.Exception.Response.GetResponseStream())
            $detail = $reader.ReadToEnd()
            $reader.Dispose()
        } catch {}
    }
    $message = "自动导入失败：" + $detail + [Environment]::NewLine + "请确认 ESP32 已联网，当前 IP 仍为 $Esp32Ip，且电脑与 ESP32 处于同一局域网。旧索引不会因失败上传而被替换。"
    Stop-WithMessage $message
}

if ($Response.status -ne "ok") {
    Stop-WithMessage "ESP32 返回导入失败：$($Response.error)"
}
if ([int]$Response.song_count -ne $LocalSongCount) {
    Stop-WithMessage "数量核对不一致：电脑生成 $LocalSongCount 首，ESP32 返回 $($Response.song_count) 首。请检查设备状态。"
}

Write-Host ""
Write-Host "[3/3] 导入完成，数量核对一致。" -ForegroundColor Green
Write-Host "成功导入：$($Response.song_count) 首"
Write-Host "索引文件：$IndexPath"
Write-Host ""
Write-Host "TF 卡歌曲目录映射已更新到 ESP32，无需重新编译或烧录固件。" -ForegroundColor Green
Write-Host ""
Read-Host "按回车键关闭窗口"
