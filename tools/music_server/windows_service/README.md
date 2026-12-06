# Windows 音乐服务器一键管理

适用环境：
- Python：D:\Python311\python.exe
- FFmpeg：C:\ffmpeg\ffmpeg.exe
- 音乐目录：D:\Music
- PCM 缓存：仓库根目录 .xiaozhi_music_cache
- 服务端口：8765
- 既有任务：MusicServer-Startup、MusicServer-Wake、MusicServer-HealthCheck

## 部署
在仓库 tools\music_server\windows_service 目录运行：
powershell -NoProfile -ExecutionPolicy Bypass -File .\Install-MusicServer-Shortcuts.ps1

安装器只检查环境和三个既有计划任务，并创建桌面快捷方式。不创建、删除、重写任何计划任务，不启动或停止服务，也不扫描或改写音乐及缓存文件。

## 日常操作
桌面快捷方式：
- 小智音乐服务管理：菜单
- 启动小智音乐服务
- 关闭小智音乐服务
- 查看小智音乐服务状态

启动会启用三个既有任务，然后调用原有 MusicServer-Wake 任务，等待本机 API 就绪。
关闭会先禁用三个既有任务以阻止自动恢复立即拉起，再停止 music_server.py --port 8765 对应的 Python 服务进程。
状态显示任务启用状态、服务进程数、API 和歌曲数。

## 保护边界
管理脚本只改变计划任务的 Enabled 状态；不改变任务触发器、Action、参数、运行账户或其他设置。关闭服务后，三个任务处于禁用状态；下次点击启动会重新启用它们。
脚本不会删除歌曲、PCM 缓存或日志，不会运行 FFmpeg 转码，不会修改 ESP32 固件。
