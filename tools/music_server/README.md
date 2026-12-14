# 小智局域网音乐服务器

本目录提供 Windows / Linux / macOS 通用的轻量 HTTP 音乐服务器。原始歌曲保存在电脑硬盘，服务器向小智 ESP32 提供统一格式的音频流：

- PCM signed 16-bit little-endian
- 24,000 Hz
- 单声道
- 裸 PCM，无 WAV 文件头

不需要在 ESP32 上安装 MP3 解码器，也不会把歌曲写入 ESP32 Flash、LittleFS 或 NVS。

## 1. 准备环境

1. 安装 Python 3.10 或更新版本。
2. 安装 FFmpeg，并确保命令行能执行 `ffmpeg -version`。
3. 将 `music_server.py` 放在运行音乐服务器的电脑上。可以单独复制此文件，不要求该电脑安装整个小智工程。

## 2. 启动服务器（Windows）

假设歌曲保存在 `D:\Music`，打开 PowerShell：

```powershell
py --version
ffmpeg -version
py .\music_server.py --music-dir "D:\Music" --port 8765
```

如果从仓库根目录运行：

```powershell
py .\tools\music_server\music_server.py --music-dir "D:\Music" --port 8765
```

服务器启动时会扫描歌曲。`.pcm` 文件直接加入曲库；其他格式首次扫描时由 FFmpeg 转码并生成 PCM 缓存，后续启动会复用缓存。源歌曲没有变化时不会重复转码。

支持格式：裸 PCM（`.pcm`，必须是 24kHz、单声道、signed 16-bit little-endian）、MP3、WAV、FLAC、M4A、AAC、OGG、OPUS、WMA、AIFF、APE。

注意：`.pcm` 是无文件头的裸 PCM，服务器不会自动识别或转换其采样率、声道数。格式不符合上述要求的 PCM 文件不能直接使用。

默认缓存目录是当前工作目录下的 `.xiaozhi_music_cache`。可通过 `--cache-dir` 指定到容量充足的磁盘：

```powershell
py .\music_server.py --music-dir "D:\Music" --cache-dir "D:\XiaozhiPcmCache" --port 8765
```

## 3. 查找电脑局域网地址

在运行服务器的电脑上另开一个 PowerShell：

```powershell
ipconfig
```

找到连接家庭 Wi-Fi / 有线局域网的网卡 IPv4 地址，例如 `192.168.3.50`。不要使用公网 IP、VPN 虚拟网卡地址或 `127.0.0.1`。

在电脑浏览器打开：

```text
http://127.0.0.1:8765/api/v1/songs
```

应该返回 JSON，包含 `version`、`format` 和 `songs`。曲目数量为 0 表示目录没有找到支持的歌曲。

ESP32 后续使用的服务器基地址形如：

```text
http://192.168.3.50:8765
```

请将示例 IP 替换为实际 IPv4 地址。

## 4. Windows 防火墙

第一次运行时，如果 Windows 防火墙询问是否允许 Python 通信，只允许**专用网络（Private networks）**，不要允许公用网络。

如果电脑和 ESP32 无法互通，在 Windows Defender 防火墙高级安全中添加入站 TCP 规则：
- 端口：8765
- 协议：TCP
- 配置文件：仅“专用”
- 操作：允许连接

不要将 8765 映射到路由器公网，也不要配置公网端口转发。此版本没有身份验证，设计用途仅限可信家庭局域网。

## 5. HTTP 接口

### 获取曲库

`GET /api/v1/songs`

响应示例：

```json
{
  "version": 1,
  "format": {
    "codec": "pcm_s16le",
    "sample_rate": 24000,
    "channels": 1
  },
  "songs": [
    {
      "id": "稳定的 16 位十六进制 ID",
      "title": "歌曲名称",
      "duration_ms": 185000,
      "size_bytes": 8880000,
      "audio_url": "/api/v1/songs/歌曲ID/audio"
    }
  ]
}
```

ID 根据歌曲相对路径生成；重命名或移动歌曲会产生新 ID。歌曲标题使用文件名（不含扩展名）。

### 获取歌曲 PCM

`GET /api/v1/songs/{id}/audio`

完整读取返回 HTTP 200。断点续播请求：

```http
Range: bytes=288000-
```

返回 HTTP 206，并包含：
- `Content-Range: bytes 288000-{文件最后一个字节}/{文件总长度}`
- `Content-Length`
- `Accept-Ranges: bytes`

Range 起点必须是偶数，以保持 16-bit PCM sample 对齐。无效范围返回 HTTP 416。

## 6. 重要说明

- 非 PCM 源文件的转换缓存与原始歌曲分开保存；删除缓存后服务器会重新转码。
- 删除 MP3 等原始源文件时，已经生成的 PCM 缓存仍作为独立曲目保留，不会因源文件缺失而从曲库消失。重新放回原始源文件时，按原 ID 合并显示，不重复列出。
- 新生成的缓存元数据会保存原曲标题和相对路径。旧版本生成的缓存若缺少标题元数据，仍会保留音频，但标题显示为“缓存歌曲 + ID”。
- `.pcm` 源文件直接从原始目录读取，不会复制到缓存目录。
- 修改或替换源文件后，服务器下次扫描会检测文件大小和修改时间并重新转码。
- 每次请求曲库都会重新扫描目录；已存在且未变化的 PCM 文件使用缓存。
- 当前服务器实现不再设置固定歌曲数量上限；标题最多显示前 64 个字符。注意：ESP32 网络曲库客户端仍有约 128 首 / 32KB JSON 的解析边界，服务器能够扫描更多歌曲，不代表设备端可以无限量加载。详见 `docs/USER_GUIDE_zh.md`。
- 转码失败的歌曲会跳过，并在服务器控制台打印原因。
- 服务器退出后，ESP32 无法获取曲库或继续播放；重新启动服务器即可恢复服务。


## 7. 运行接口测试

协议测试使用 Python 标准库，不需要安装 FFmpeg，也不会访问真实音乐目录：

```powershell
py .\tools\music_server\test_music_server.py
```

测试覆盖曲库 JSON、完整 PCM 响应、HTTP Range 206、奇数字节偏移 416、不存在歌曲 404、原始源文件删除后 PCM 缓存仍可作为独立曲目提供，以及 WMA 文件扫描、FFmpeg 转码参数和 PCM 缓存复用（WMA 转码测试使用模拟 FFmpeg，不要求测试机安装 FFmpeg）。
