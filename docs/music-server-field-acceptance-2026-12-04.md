# 音乐服务器裸 PCM 曲库扫描实机验收记录

- 日期：2026-12-04
- 分支：`feature/music-playback`
- 验收范围：音乐服务器扫描新增裸 PCM 文件、曲库 API 返回、ESP32 曲库刷新，以及小智通过 MCP 查询曲目数量和名称。
- 验收性质：本记录只固化本轮实际完成的验证，不代表音乐系统所有功能均已完成最终验收。

## 1. 故障原因与处理

本轮发现服务器 API 未显示新加入的 7 首 PCM 文件。检查确认：

1. 磁盘上的 `tools/music_server/music_server.py` 已包含 `.pcm` 支持和裸 PCM 直接服务逻辑。
2. 原 Python 服务进程启动时间早于磁盘脚本更新时间。运行中的 Python 进程不会自动重新加载后来修改的脚本，因此旧进程仍执行旧代码。
3. 音乐目录实际为 `D:\\Music`，并非项目下的 `music` 目录。
4. 原缓存位于项目目录 `.xiaozhi_music_cache`，不是音乐目录下的缓存目录。

处理方式：停止旧服务进程，使用明确的绝对路径参数重新启动服务，确保运行进程加载当前磁盘脚本，并固定原有缓存目录。

当前推荐启动命令：

```powershell
Set-Location "D:\\project\\doubaoreminder\\xiaozhi-esp32"
& "D:\\Python311\\python.exe" `
    .\\tools\\music_server\\music_server.py `
    --music-dir "D:\\Music" `
    --cache-dir "D:\\project\\doubaoreminder\\xiaozhi-esp32\\.xiaozhi_music_cache" `
    --ffmpeg "C:\\ffmpeg\\ffmpeg.exe" `
    --host 0.0.0.0 `
    --port 8765
```

## 2. 本轮新增的裸 PCM 文件

服务器此前未返回以下 7 个文件；重启服务后均已进入曲库：

| 文件名 | 文件大小（字节） |
| --- | ---: |
| One Man'sDream.pcm | 7,800,372 |
| 故乡的原风景.pcm | 13,580,172 |
| 极度放松睡眠轻音乐.pcm | 10,384,614 |
| 欢沁.pcm | 9,326,342 |
| 激情燃烧的岁月背景音乐.pcm | 6,274,404 |
| 茶茗-静心禅乐.pcm | 15,022,010 |
| 那个夏天.pcm | 7,396,624 |

裸 PCM 文件按 24 kHz、单声道、signed 16-bit little-endian 格式直接读取和提供服务，不经过 FFmpeg 转码，也不复制到缓存目录。

## 3. 实机验收结果

### 服务器端

- 重启后调用曲库 API，返回 28 首歌曲。
- 上述 7 首新增裸 PCM 均出现在返回列表中。
- 曲库缓存目录保持原路径：项目根目录下的 `.xiaozhi_music_cache`。

### ESP32 与 MCP

设备通过 `self.music.list` 刷新曲库，日志确认：

```text
MusicLibrary: Loaded 28 song(s)
Application: MCP music library refreshed: 28 song(s)
```

### 语音交互

用户询问“这里面有多少首歌？”，小智最终回答“曲库里有28首歌”。

用户随后要求列出歌曲名称，小智成功列出了实际曲目名称，包括新增的裸 PCM 曲目。设备日志再次确认加载 28 首。

因此，本轮已实机确认以下链路正常：

```text
D:\\Music 文件扫描
    -> 音乐服务器曲库刷新
    -> API 返回 28 首
    -> ESP32 self.music.list 拉取并解析
    -> MCP 向模型提供曲库
    -> 小智回答曲目数量并列出曲名
```

## 4. 缓存保护与待处理事项

当前缓存目录中有既有 PCM 缓存文件，其中部分条目显示为“缓存歌曲 <ID>”。它们可能是原 MP3 源文件删除后保留下来的转码缓存。仅凭文件大小相同，不能证明缓存与新增裸 PCM 是同一音频。

因此：

- 不删除、不移动、不覆盖现有 `.xiaozhi_music_cache` 内容。
- 保留“源文件已删除时，转码缓存仍作为独立曲目”的既有行为。
- 后续单独调查缓存 metadata 中的标题恢复，以及缓存曲目与原始 PCM 是否存在真实重复。
- 在完成内容级比对和备份前，不执行去重删除。

## 5. 验收结论

<PRIVATE_DATE> 本轮实机验收通过：服务器成功发现新增 7 首裸 PCM，API 返回 28 首；ESP32 成功加载 28 首；小智能查询数量并列出歌曲名称。

本记录固化的是上述曲库扫描与查询链路，不扩大为对周期音乐闹钟、所有播放控制场景或整个音乐系统的全面验收。
