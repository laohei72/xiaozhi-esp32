# 音乐播放功能架构设计（ESP32-S3 / v1）

- 日期：2026-12-03
- 开发分支：`feature/music-playback`
- 基线：v1.0 冻结提交 `5ba14ae1533561369ede7ec3431939cc87e8e5e9`
- 状态：音乐播放、MCP 控制、自动退出对话、提醒抢占与提醒完成后断点恢复均已通过 ESP32-S3 实机验证；详见第 14 节

## 1. 目标与范围

在不破坏现有小智对话、提醒播报、净水器接入和 LittleFS 提醒存储的前提下，让 ESP32-S3 通过家庭局域网 HTTP 播放另一台电脑保存的音乐。

第一版目标：

- 电脑端保存原始歌曲并预先转码，不在 ESP32 上解码 MP3。
- ESP32 通过 HTTP 流式读取统一 PCM 数据。
- 支持歌曲列表、播放、暂停、继续、停止、状态查询。第一版不实现“下一首”接口。
- 音乐、提醒、AI 对话及通知共享同一扬声器，Application 负责唯一仲裁。
- 提醒可以打断音乐；提醒播报、自动监听及用户回应全过程音乐保持暂停；回应流程结束后从精确中断位置恢复。
- 音乐服务器离线或播放失败不得影响小智主体和提醒系统。
- 不将歌曲写入 ESP32 Flash、LittleFS 或 NVS。

本阶段不引入 MP3 解码器，不改变提醒 TTS 的实现，不更改净水器固件。

## 2. v1.0 代码审查结果

审查对象为本分支基线中的以下文件：

- `main/application.h` / `main/application.cc`
- `main/audio/audio_service.h` / `main/audio/audio_service.cc`
- `main/audio/audio_codec.h`
- `main/reminder/pcm_tts_player.h` / `main/reminder/pcm_tts_player.cc`
- `main/reminder/reminder_tools.cc`
- `main/water/water_tools.cc`
- `main/CMakeLists.txt` / `main/idf_component.yml`
- `main/boards/bread-compact-wifi/config.h` / `compact_wifi_board.cc`

### 2.1 音频格式约束已由代码确认

Bread Compact Wi-Fi 板配置：

- `AUDIO_OUTPUT_SAMPLE_RATE = 24000`
- 音频输出为单声道。
- `AudioService::BeginPcmPlayback()` 明确拒绝采样率不等于 codec 输出采样率、或非单声道的输入。
- 该 PCM 路径不做隐式重采样。

因此音乐数据进入 ESP32 播放路径前必须已转换为 **24,000 Hz、单声道、signed 16-bit little-endian PCM**。

### 2.2 现有 PcmTtsPlayer 不适合作为音乐播放器

`PcmTtsPlayer` 的职责是一个有限时长的 TTS PCM 会话：

- 自己创建 FreeRTOS worker。
- 通过 reader 回调取数据。
- 调用 `BeginPcmPlayback / WritePcmData / EndPcmPlayback`。
- 支持取消，但没有暂停、断点续播、曲目队列或媒体元数据。
- 它与提醒状态回调绑定，不应将音乐塞入这个类，也不应改变其已验证的提醒行为。

结论：新增独立 `MusicPlayer`，与 `PcmTtsPlayer` 平级；两者只共享底层 `AudioService` PCM 输出接口。

### 2.3 AudioService 的队列行为决定了正确的暂停方式

当前 `MAX_PLAYBACK_TASKS_IN_QUEUE = 2`。PCM 写入可能已经进入 AudioService 队列，但尚未真正输出到扬声器。若暂停时直接 Abort 并从“已读取字节数”恢复，会跳过队列中尚未播放的音频。

因此暂停不能简单地“记录 HTTP 已读取偏移，然后 Abort”。

**确定采用排空式暂停：**

1. 主任务向 MusicPlayer 发出 Pause 请求。
2. MusicPlayer 停止继续读取 HTTP 数据；最多完成当前正在处理的数据块。
3. 将已接收的 PCM 尾部交给 `EndPcmPlayback()`。
4. 等待 AudioService 播放队列完全排空。
5. 只有 End 成功、确认已排空后，才提交新的可恢复字节偏移并报告 Paused。
6. 随后 Application 才允许提醒或其他高优先级音频源取得扬声器。

这保证已计入恢复偏移的音频确实已经播放，而不是仅仅进入队列。若排空失败，不能谎称位置精确；应将本次暂停报告为错误并按失败策略处理，不能静默跳过音频。

### 2.4 Application 已经是自然的仲裁中心

- MCP 工具调用最终由 `Application::Schedule()` 切回主任务执行。
- 提醒的到期判定、播报启动、双遍播放和回应监听均在 Application 中调度。
- `StartPcmTtsSession()` 会重置共享播放解码队列、切换 Speaking 状态；不能与音乐 PCM 会话并行。
- `reminder_response_listening_` 标识提醒的回应监听阶段；`StartReminderResponseListening()` 在两遍播报结束后打开监听。
- 提醒回应可以包含多轮用户/助手交互，不能只在提醒 TTS 播报完成时恢复音乐。

因此播放器控制和音频所有权变更全部由 Application 主任务串行执行；MCP 回调不得直接从任意任务操作 AudioService 或播放器状态。

## 3. 音乐数据格式与服务器协议

### 3.1 第一版统一音频格式

建议服务器将原始歌曲转码为无 WAV 头的裸 PCM 文件（扩展名建议 `.pcm`）：

- PCM signed 16-bit little-endian
- 24,000 samples/second
- 1 channel / mono
- 每秒 48,000 bytes

示例 FFmpeg 命令：

```bash
ffmpeg -i "input-song.mp3" -vn -ac 1 -ar 24000 -c:a pcm_s16le -f s16le "output-song.pcm"
```

选择裸 PCM 而不是固定假设 44 字节 WAV 头，原因：

- HTTP Range 的偏移量直接等于 PCM 字节偏移量。
- 不需要在 ESP32 解析 WAV RIFF chunk 或处理可变长度 metadata。
- 暂停/恢复不必处理 WAV 文件头。
- 文件长度可直接换算播放时长：`duration_ms = size_bytes * 1000 / 48000`。

源 MP3/WAV/FLAC 等原文件保留在电脑；转码文件只是服务器播放缓存，可随时重新生成。音乐文件不写入 ESP32 存储。

### 3.2 HTTP API 合约

第一版仅需轻量局域网 HTTP 服务，不需要 DLNA、NAS 或公网服务。

歌曲列表：

- `GET /api/v1/songs`
- 返回版本化 JSON，包含统一 PCM 格式信息和歌曲数组。
- 每首歌至少包含稳定 `id`、`title`、`duration_ms`、`size_bytes`、音频 URL。

示例：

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
      "id": "song-001",
      "title": "示例歌曲",
      "duration_ms": 185000,
      "size_bytes": 8880000,
      "audio_url": "/api/v1/songs/song-001/audio"
    }
  ]
}
```

音频数据：

- `GET /api/v1/songs/{id}/audio`
- 必须支持 `Range: bytes=N-`。
- 支持 Range 时返回 `206 Partial Content`、`Content-Range`、`Content-Length`、`Accept-Ranges: bytes`。
- 不带 Range 时允许返回 `200 OK` 全文件。
- ESP32 恢复时以已确认播放的 PCM 字节偏移请求后续内容。
- 偏移量必须按 2 字节 PCM sample 对齐。
- 文件在播放期间被服务器替换或长度变化时，客户端应检测响应范围/长度异常并停止该曲，不能拼接不同版本的数据。

服务器仅绑定家庭局域网接口；第一版不做公网映射。服务端具体运行脚本和操作步骤单独成文，避免将 PC 服务与 ESP32 播放器耦合。

## 4. ESP32 模块边界

建议新增目录：

- `main/music/music_player.h`
- `main/music/music_player.cc`
- `main/music/music_library_client.h` / `main/music/music_library_client.cc`：独立异步曲库客户端，与播放器解耦。

### 4.1 MusicPlayer 职责

- 获取并解析歌曲列表。
- 按歌曲 ID 打开 PCM HTTP 流。
- 校验 HTTP 状态码、Content-Length、Range/Content-Range 和 PCM 格式元数据。
- 分块读取并写入 AudioService PCM 会话。
- 管理曲目、播放状态、播放偏移和错误状态。
- 支持 Play / Pause / Resume / Stop / Status。第一版不实现 Next。
- Pause 使用排空式暂停；Resume 使用 HTTP Range 从确认偏移重新打开流。
- 网络错误、HTTP 错误、服务器断线时关闭会话、释放资源并向 Application 报告失败。

MusicPlayer 不负责：

- 修改 DeviceState。
- 决定提醒是否可以打断。
- 直接调用 MCP Server。
- 修改提醒任务状态。
- 管理百度/Azure TTS 凭据。
- 保存音乐文件到 ESP32 Flash。

### 4.2 HTTP 实现

优先使用 ESP-IDF 自带 `esp_http_client`，直接连接家庭局域网 HTTP 服务。实现时必须验证所用 ESP-IDF 6.1.1 API 的打开、设置 Range header、读取响应头、分段读取、关闭和取消行为。

HTTP 读取不能在 Application 主循环中执行；必须由 MusicPlayer worker 完成。暂停/停止请求应可中断或尽快结束阻塞读取，关闭 HTTP client 必须由拥有该 client 的 worker 执行，避免跨任务并发操作同一 transport。

在 `main/CMakeLists.txt` 中显式声明所需 ESP-IDF 组件依赖（预计为 `esp_http_client`），不依赖其他组件的传递依赖。

## 5. Application 音频资源仲裁

### 5.1 所有权模型

建议由 Application 主任务独占修改以下枚举：

```cpp
enum class AudioSource {
    kNone,
    kMusic,
    kReminder,
    kNotification,
    kConversation,
};
```

这里不仅包括音乐和提醒，也覆盖现有通知与 AI 对话输出；否则仅用 `kNone/kMusic/kReminder` 会漏掉实际共享扬声器的来源。

MCP 工具、定时器回调和播放器 worker 均不得直接修改所有权枚举。worker 通过回调调用 `Application::Schedule()`，由主任务完成状态转换。

### 5.2 优先级

从高到低：

1. 提醒播报及其回应监听会话
2. 用户主动发起的 AI 对话（唤醒词/手动监听、助手回答）
3. 系统通知/提示音
4. 背景音乐
5. 空闲

实际切换时遵循“先停止/排空低优先级音频，再启动高优先级音频”，禁止两个 PCM 源同时写入 AudioService。

### 5.3 提醒打断音乐的完整流程

提醒到期时：

1. ReminderManager 正常将任务标记为 playing；提醒任务业务逻辑不变。
2. 若音乐占用音频资源，Application 请求 MusicPlayer 排空式暂停。
3. 暂停完成回调切回 Application 主任务。
4. Application 确认音乐已 Paused、音频队列已排空，再播放现有 Ding。
5. Ding 播放结束后，继续调用原有 `StartReminderTts()`，沿用百度/Azure、两遍播报、原回应监听流程。
6. 在提醒回应会话期间保持音乐暂停；用户可以有多轮回应与助手答复。
7. 只有提醒回应会话真正结束、设备重新回到可播放音乐的空闲状态，才恢复原曲。
8. 恢复使用 Pause 确认的字节偏移发起 HTTP Range 请求。

音乐不得在以下时点恢复：第一遍提醒结束、两遍提醒结束、自动监听刚启动、用户刚说完但模型仍在处理、模型仍在回答、提醒工具已调用但助手确认答复尚未结束。

### 5.4 提醒回应会话结束条件

根据当前代码，`reminder_response_listening_` 会在不同路径结束，包括：

- 提醒任务已由模型工具明确解决，后续回应监听宽限期结束。
- 服务端关闭音频通道/发送 goodbye。
- 回应监听因网络或状态异常退出。
- 监听处理超时，提醒按现有逻辑重试/延期。

音乐恢复必须同时满足：

- 提醒回应监听标志已结束；
- 没有正在播放的提醒 PCM / Ding；
- DeviceState 已回到 `kDeviceStateIdle`；
- 没有正在进行的 AI 会话、通知或其他高优先级音频。

若提醒回应结束后设备仍处于 Listening / Speaking / Connecting，继续保持音乐暂停，直到对话真正关闭。

### 5.5 AI 对话对音乐的抢占

音乐播放时，检测到唤醒词或用户主动开始监听，应暂停并排空音乐，再继续原有连接/监听/对话流程。不得让音乐播放器改变现有小智 DeviceState 或绕开原有 wake-word、protocol、AEC 流程。

助手回答结束后，如果设备仍处于 Listening（等待用户继续说话），音乐继续暂停；当对话真正结束并回到 Idle，且无提醒回应会话时，才恢复音乐。

### 5.6 用户控制与并发请求

所有音乐 MCP 工具调用都转换为 Application 主任务中的命令：

- `self.music.list`
- `self.music.play`
- `self.music.pause`
- `self.music.resume`

- `self.music.stop`
- `self.music.status`

控制语义：

- `play` 在高优先级音频占用期间不能抢占提醒或 AI 对话；可记录待播放请求，或返回“当前忙碌”。
- 用户主动 `pause/stop` 的意图必须压过自动恢复标志；用户停止后提醒结束不能擅自重新播放。
- 自动提醒暂停与用户手动暂停必须区分，避免提醒结束时覆盖用户的暂停意图。

- worker 回调必须带 session/generation ID，过期回调不能修改新曲状态。
- 服务器离线时，工具返回清晰错误；不重启设备、不改变提醒状态。

## 6. 关键状态与数据

MusicPlayer 至少维护：

- 当前歌曲 ID、标题、PCM 文件总字节数、时长。
- 当前已确认播放的 PCM 字节偏移（偶数对齐）。
- 当前 HTTP session / generation ID。
- worker 状态：Idle / Opening / Playing / PauseRequested / Draining / Paused / Stopping / Error。
- 用户是否明确要求暂停或停止。
- 自动暂停原因：Reminder / Conversation / Notification。
- 是否允许自动恢复。

Application 至少维护：

- AudioSource owner。
- 待启动的提醒（在音乐排空期间不可丢失）。
- 当前高优先级占用原因。
- 音乐是否因自动抢占而暂停。
- 用户是否在自动暂停后手动改变了音乐意图。

不把这些短期运行态写入 NVS 或 LittleFS；重启后不自动恢复音乐，避免上电后突然播放。

## 7. 失败与恢复策略

- 音乐服务器不可达：音乐功能失败，释放资源；小智/提醒照常运行。
- 歌曲列表 JSON 错误：不覆盖上一份有效列表；返回列表读取错误。
- HTTP Range 不被支持或 Content-Range 不匹配：禁止假装断点续播；暂停恢复失败时明确报告，允许用户从头播放。
- 播放中网络断开：关闭会话，保留最后一个已排空确认的偏移；重试次数有限，不在提醒/对话期间自动重试。
- AudioService Begin/Write/End 失败：释放音乐所有权；不调用 ResetDecoder 去破坏可能属于其他来源的会话。
- 设备重启：不保存或恢复播放会话。
- 提醒优先：提醒播放启动失败时沿用现有提醒重试逻辑，不能因为音乐状态而标记提醒完成。

## 8. 实施阶段

### 阶段 A：架构基线（本提交）

- 完成 v1.0 代码只读审查。
- 固化 PCM 格式、HTTP Range、MusicPlayer 与 Application 仲裁设计。
- 不修改运行时代码。

### 阶段 B：独立 MusicPlayer（代码已实现，待本地编译验证）

- `MusicPlayer`：独立 PCM worker，支持 Play/Pause/Resume/Stop；暂停和停止采用排空式结束，恢复通过 HTTP Range 请求已确认播放偏移。
- `MusicLibraryClient`：独立 FreeRTOS worker 获取 `GET /api/v1/songs`，主任务不执行网络读取或 JSON 解析。
- 曲库响应限制为 32KB、最多 128 首；严格校验 `version=1`、`pcm_s16le`、24kHz、单声道，以及歌曲 ID、标题、音频 URL、偶数字节长度和时长。
- 曲库刷新失败时保留上一份有效列表；回调运行在 worker 上下文，调用方必须 Schedule 到 Application 主任务。
- 曲库客户端输出 `std::vector<MusicPlayer::Track>`，可直接交给播放器；暂不注册 MCP，也不接入 Application 音频仲裁。
- 本阶段代码已完成本地编译和实机验证；待播放请求排队、HTTP Range、暂停排空及恢复均已验证。第一版不实现 Next。

### 阶段 C：Application 仲裁

- 加入 AudioSource 所有权与主任务串行命令。
- 提醒到期时先暂停并排空音乐，再运行原提醒流程。
- 提醒回应监听完整结束后恢复音乐。
- AI 对话、通知对音乐的抢占和恢复按统一规则接入。

### 阶段 D：PC 音乐服务器（首版代码已提交，待 Windows 实测）

- 新增 `tools/music_server/music_server.py`：标准库 HTTP 服务，支持歌曲目录扫描、FFmpeg 转码、PCM 缓存和 HTTP Range。
- 新增 `tools/music_server/README.md`：Windows 启动、防火墙和局域网配置说明。
- 新增 `tools/music_server/test_music_server.py`：曲库 JSON、完整 PCM、206 Range、416 非法偏移和 404 不存在曲目的协议测试。
- 服务端统一输出 24kHz mono s16le 裸 PCM；曲库最多 64 首、标题最多 64 字符，以保证 JSON 不超过 ESP32 客户端 32KB 限制。
- 服务器默认监听 `0.0.0.0:8765` 以供局域网设备访问；没有身份验证，必须只在可信家庭局域网使用，并将 Windows 防火墙规则限制为专用网络。
- 待在 Windows 电脑上运行协议测试，使用真实歌曲验证首次转码、缓存复用、Range 续读和源文件变更后的缓存刷新。

### 阶段 E：MCP 与实机验收

- 注册 `self.music.*` 工具。
- 语音控制播放、暂停、继续、停止、查询。
- 完成下列测试矩阵后才视为可交付。

## 9. 验收测试矩阵

1. 正常播放一首长歌曲，PCM 连续、无变速、无声道异常。
2. 手动暂停后继续，位置连续，无重复或跳过。
3. 播放时提醒到期：音乐先停止并排空，再 Ding、双遍 TTS。
4. 提醒播报完成后进入自动监听：音乐不恢复。
5. 用户说话、模型处理、助手答复、多轮回应期间：音乐始终不恢复。
6. 提醒任务明确完成，回应会话结束并回到 Idle：从精确位置恢复。
7. 用户在提醒期间手动停止音乐：提醒结束后不得自动恢复。
8. 连续两个提醒到期：音乐只在所有待处理提醒回应流程结束后恢复。
9. 播放时唤醒小智：音乐先暂停排空，再进入原有 AI 对话。
10. AI 对话尚在 Listening 时音乐保持暂停；对话真正结束后才恢复。
11. 播放时 PC 关机/断网：音乐错误隔离，不影响小智及提醒。
12. HTTP Range 服务器返回错误范围/不支持 Range：不得错误续播或静默跳过数据。
13. 提醒 TTS 播放失败、被打断或网络中断：沿用现有提醒状态/重试语义。
14. 运行期间观察 heap/minimum free heap、任务栈和队列，不出现长期内存增长或任务泄漏。

## 10. 本阶段结论

第一版不使用 MP3 解码器，也不复用 `PcmTtsPlayer` 作为音乐播放器。采用独立 `MusicPlayer` + 裸 PCM HTTP Range + 排空式暂停 + Application 主任务音频仲裁。

**关键正确性条件：只有 AudioService 确认排空后才能保存恢复偏移；只有提醒回应会话和整个 AI 对话真正结束后才能自动恢复音乐。**


## 11. 阶段 B 当前实现进度（2026-12-03）

已提交的代码：

- `main/music/music_player.h`：独立播放器接口、曲目信息、运行状态和完成结果。
- `main/music/music_player.cc`：使用 ESP-IDF `esp_http_client` 以 HTTP Range 打开裸 PCM 文件，分块读取并写入 AudioService。
- `main/CMakeLists.txt`：注册 `music/music_player.cc`，显式添加 `esp_http_client` 组件依赖。

目前实现的行为：

- 校验 24kHz、mono 输出设备条件及歌曲文件字节数。
- 从头播放时要求完整 200 响应，断点续播时要求 206，并校验 Content-Range 起点、总长度和响应长度。
- PCM 按 16-bit sample 对齐；暂停时保留未成对字节，恢复 Range 从最后已提交的偶数字节位置重新请求。
- 暂停/停止均停止继续读取，调用 `EndPcmPlayback()` 并等待队列排空后才回调；排空失败不更新恢复偏移。
- HTTP client 的创建、读取、关闭和 cleanup 全部由播放器 worker 自己执行。
- worker 回调带 session ID，调用者必须切回 Application 主任务更新 UI/仲裁状态。

尚未完成：

- 歌曲列表 API 的异步获取与 JSON 解析。
- Application 音频所有权、提醒打断/恢复和 AI 对话抢占接入。
- MCP 音乐工具。
- PC 端转码与 HTTP Range 服务。
- 本地 ESP-IDF 编译、CI 构建和实机测试。

特别说明：当前代码是阶段 B 的底层 PCM 流播放器，不是可直接交付的完整音乐功能。必须先在用户本地 ESP-IDF 6.1.1 环境编译，修复编译问题后，再继续接入 Application，避免未经验证的播放器代码触碰已稳定的提醒主链路。


## 10. PC 音乐服务器首版接口实现

服务器实现位于 `tools/music_server/`。服务器与 ESP32 曲库客户端采用同一份字段契约：`version`、`format`、`songs[]`，歌曲字段为 `id`、`title`、`duration_ms`、`size_bytes`、`audio_url`。音频端点支持完整 GET 和 `Range: bytes=N-`，对奇数字节偏移返回 416，确保 PCM 16-bit sample 不错位。

源歌曲只保留在电脑音乐目录；转码 PCM 放在电脑缓存目录。ESP32 不保存音乐文件。


## 12. UART 曲库与播放实机验证入口（2026-12-03）

当前已在 `feature/music-playback` 增加临时串口命令，复用现有 UART0 stdio REPL，不安装第二套 UART 驱动：

- `music list`：异步 GET `http://192.168.3.180:8765/api/v1/songs`，校验后在串口打印曲目。
- `music play N`：播放刚才读取的曲库中第 N 首歌曲。
- `music pause`：请求停止 HTTP 读取，排空已提交 PCM 后保存续播字节偏移。
- `music resume`：通过 HTTP Range 从最后确认的偶数字节偏移继续。
- `music stop`：停止当前播放。
- `music status`：查看播放器状态、曲目及已确认偏移。

Application 持有 MusicPlayer 与 MusicLibraryClient。串口 REPL 只调用 Application 的线程安全入口；所有播放器操作在 Application 主任务执行。曲库和播放器 worker 的完成回调均通过 `Schedule()` 回到主任务。

本阶段的抢占保护：

- 播放期间保持“你好小智”唤醒词可用；检测到唤醒词后先暂停并排空音乐，再继续原有 `BeginWakeWordInvoke()` 流程。
- 用户通过按键主动开始对话时，第一次按键先请求音乐暂停，待排空后再次按键开始原有监听流程；对话完全回到 Idle 后自动续播。
- 提醒到期时先暂存提醒任务并暂停音乐；排空完成后才启动原有 Ding、双遍提醒 TTS 和回应监听流程。回应流程真正结束并回到 Idle 后才自动续播。
- 用户手动执行 `music pause` 或 `music stop` 会清除自动续播意图，不会被提醒/对话结束时的自动恢复覆盖。
- 通知或本地 PCM TTS 不允许在音乐播放器仍占用输出时启动。

服务器地址当前固定为本轮已验证的家庭局域网地址 `192.168.3.180:8765`。如电脑 DHCP 地址改变，需要同步修改 `kMusicServerBaseUrl` 后重新编译。

串口曲库与播放入口、MCP 曲库/控制/状态工具、待播放请求排队、自动结束对话并启动音乐，以及音乐与提醒/AI 对话之间的暂停和恢复，均已完成本地编译和 ESP32-S3 实机验证。当前没有实现 `self.music.next`；用户明确取消了第一版“下一首”功能。


## 13. MCP 音乐工具与待播放排队（2026-12-04）

当前分支新增三个模型可见 MCP 工具：

- `self.music.list`：返回曲库歌曲 ID、标题和时长。
- `self.music.control`：支持 `play`、`pause`、`resume`、`stop`。
- `self.music.status`：返回播放器状态、当前曲目和最后确认的续播字节偏移；额外报告待播放请求及曲目信息。

实现文件：

- `main/music/music_tools.h`
- `main/music/music_tools.cc`
- `main/application.h/.cc`
- `main/CMakeLists.txt`

线程与执行约束：

- `McpServer::DoToolCall()` 将工具回调安排到 Application 主任务；播放器 worker 仍只负责 HTTP/PCM 工作。
- 网络连接事件触发一次后台曲库预加载，下载与 JSON 解析始终在独立 worker 执行，完成回调通过 `Application::Schedule()` 更新主任务中的曲库缓存。若用户在预加载完成前调用 `self.music.list`，工具返回 `status=loading`，稍后再次调用即可取得列表。
- 播放必须使用 list 返回的精确 `song_id`；固件不根据模型猜测或拼接 ID。
- `play` 校验精确 song_id 后保存到 Application 的单项 `pending_music_play_`；新请求覆盖旧待播放选择，不积累队列。
- `play` 在 Speaking、Listening、通知或提醒期间仍可接受，但不会直接启动播放器；音乐只在设备真正进入 `kDeviceStateIdle` 后尝试启动。
- Idle 启动前再次检查提醒优先级及通知、PCM TTS、提醒回应等状态；若有到期提醒，先交给提醒流程，音乐请求继续保留。
- `HandleReminderTick()` 在空闲且没有待处理提醒时也会重试待播放请求，避免播放器短暂启动失败后请求永久滞留。
- `stop` 显式清除待播放请求；若没有活动音乐但存在待播放请求，仍视为成功取消。用户主动 pause/stop 继续清除自动续播意图；提醒/对话自动暂停和恢复逻辑不变。
- 当前 `self.music.control` 尚未实现 `next`。下一阶段需要先实现切歌时的排空、曲目切换和自动暂停期间更新待恢复曲目的语义，不能用立即启动第二个 PCM 会话的方式绕过队列排空。

本轮待播放排队修复尚未经过用户本地 ESP-IDF 编译和设备端实测。必须验证：对话期间接受播放、Idle 后启动、排队期间提醒优先插播、提醒回应结束后启动、连续 play 覆盖、stop 取消排队，以及原有暂停/续播/唤醒词打断流程未回归，方可视为交付完成。


## 14. 音乐与提醒交叉流程实机验收（2026-12-04）

### 14.1 验收环境与版本

- 仓库：`laohei72/xiaozhi-esp32`
- 分支：`feature/music-playback`
- 验收代码：`233b24055ccf1029857ebe7f28f0ef2a1e8cdd95`（自动结束音乐请求对话的修复）
- 设备：ESP32-S3，16MB Flash，8MB PSRAM
- 音乐服务器：家庭局域网 HTTP PCM 曲库
- 提醒 TTS：百度 TTS，24kHz mono PCM
- 本节记录来自用户提供的设备运行日志；不代表对未出现日志证据的功能作出验收。

### 14.2 已通过的音乐基础行为

- 播放《欢沁》《Beautiful In White》《Celebration》《无垠地平线》等曲目成功。
- 音乐播放期间检测到唤醒词，先等待 PCM 排空并暂停音乐，再进入原有语音连接和对话流程。
- 用户在对话中提出播放请求时，系统接受待播放请求；助手当前确认语音结束后通过 MQTT goodbye 关闭会话，设备从 Speaking 回到 Idle，再启动待播放曲目。
- 音乐播放期间再次请求换曲，新的待播放曲目在对话结束后正常启动。
- 音乐暂停后可通过已确认的 PCM 字节偏移执行 HTTP Range 续播。
- 用户停止音乐后，播放器正常停止；后续播放请求仍可正常启动。
- 净水器状态查询不会破坏音乐控制；净水器查询结束后仍可继续发起播放请求。

### 14.3 提醒打断音乐与完成后恢复：通过

实机测试流程：

1. 播放《无垠地平线》。
2. 创建 60 秒后的“该喝水啦”提醒。
3. 提醒到期后，Application 记录 `Pausing music before due reminder 137`。
4. MusicPlayer 会话 6 以 `paused` 结束；之后提醒任务进入播放流程。
5. 百度 TTS 第一遍播报成功，等待 2 秒后第二遍播报成功。
6. 第二遍结束后，ReminderManager 记录 `Reminder 137 playback finished; awaiting user response`。
7. 系统进入自动回应监听；音乐在整个回应会话期间保持暂停。
8. 用户先说“好”，再说“我马上就喝水”，系统没有将提醒提前标记完成。
9. 用户明确说“这个任务已经完成了”后，模型调用 `self.reminders.respond`，日志记录 `Reminder 137 explicitly completed and retained in history`。
10. 助手完成确认答复，设备回到 Idle。
11. 音乐从已确认的 PCM byte `479232` 恢复，而不是从头播放。
12. 音乐恢复后再次检测到唤醒词，音乐正常暂停，语音对话正常开始。

结论：音乐恢复条件确实覆盖了提醒的双遍播报、自动监听、多轮用户/助手交互、工具标记完成以及最终回到 Idle 的完整生命周期；不是在提醒 TTS 播放结束时提前恢复。

### 14.4 提醒回应语义：通过

- 单独的“好”没有触发提醒完成。
- “我马上就喝水”没有触发提醒完成。
- 明确表达“这个任务已经完成了”后，才调用完成工具。
- 完成的提醒保留在历史中。
- 助手完成最终确认并回到 Idle 后，音乐才恢复。

### 14.5 音频上传与内存观测

日志显示提醒回应音频上传统计：

```text
Reminder audio uplink 10s: popped=302 attempted=302 sent=302 failed=0 discarded=0
```

内存观测：

- 常规运行 free SRAM 约 124–130 KB。
- 本轮 minimum free SRAM 约 14,876 bytes；提醒到期、播放器暂停附近曾记录约 18,056 bytes。
- 后续日志中 free SRAM 回升至约 130 KB，minimum 值保持约 14.8 KB。
- 本轮未观察到崩溃、重启或持续性 free SRAM 下降。
- minimum free SRAM 低于此前约 20 KB 的观测值，列为持续观察项；当前没有证据证明已造成运行故障，不据此贸然修改播放器或任务栈。

### 14.6 仍需单独验证或处理的事项

- 本轮日志没有明确显示 Ding/提示音播放事件，因此不能据此判定提醒前提示音已经通过实机验收。
- 尚未专门验证用户在提醒回应期间手动 `stop` 音乐后，提醒结束是否始终不恢复音乐。
- 尚未专门验证连续多个提醒到期时，音乐是否一直保持暂停直到所有提醒回应流程结束。
- LittleFS 启动日志曾显示恢复提醒任务，但本轮没有重启前后逐项核对活动提醒和完成历史，不能将完整持久化验收标记为通过。
- 用户说“播放欢线/欢信”时，语音识别出现近音字偏差；此前模型曾先调用外部 `search_music`。随后在提交 `cedd033c78f4497457ee94e03216e74b83f84450` 中，已加强 `self.music.list` / `self.music.control` 的本地曲库优先规则，要求先查本地候选、近音不确定时确认。该规则属于模型工具指引，仍需持续通过实机日志验证。
- 日志中偶尔出现 MQTT 音频包 wrong sequence 与 duplicate/old sequence 警告；本轮上传统计未显示失败，且对话流程继续正常。暂列观察项，不在缺少复现证据时修改 MQTT 音频链路。

### 14.7 本阶段结论

**音乐播放、音乐请求自动结束对话、音乐被提醒抢占、提醒双遍 TTS、提醒回应期间保持暂停、明确完成后在 Idle 恢复原曲，已通过本轮 ESP32-S3 实机测试。**

本次验收仅更新文档，不修改已通过的 MusicPlayer、提醒状态机、PCM 播放和 Application 音频仲裁代码。后续优先处理本地曲库优先搜索规则，并继续观察最低 SRAM；未验收项目保持明确标记。


## 14.8 模型工具语义边界与补充实机观察（2026-12-04）

### 当前能力边界

- 待播放请求只有一个 `pending_music_play_` 槽位，不是多首队列。设备忙碌时最多暂存一个待播放选择；后来的新播放请求会覆盖此前待播放选择。正在播放的当前曲目不计入这个待播放槽位。
- 当前没有 repeat、loop 或指定播放次数功能。用户要求连续播放 N 遍时，助手必须说明当前版本只能单次播放，不能声称已安排多遍，也不能通过重复调用 play 工具模拟循环。
- 当前没有播放历史查询能力。状态工具只提供当前播放状态、曲目、已确认续播偏移及待播放请求信息；不能声称能够查询历史曲目。
- 指定歌曲时应先查询本地曲库；只有用户明确要求外部搜索，或在获知本地未收录后明确同意，才允许外部音乐搜索。语音识别近音字先比较本地候选；候选不唯一时向用户确认。
- 第一版仍不提供 `next` 工具。

### 最近一轮设备日志补充观察

- 指定播放《欢沁》时，模型先调用 `self.music.list`，再以曲库返回的精确 ID 调用播放；本地曲库优先路径成功。
- 从音乐播放中唤醒小智，音乐暂停后进入正常语音对话。
- 用户要求换歌时，模型查询本地曲库并成功播放《那个夏天》。
- 用户随后要求《欢沁》连续播放三遍。助手曾口头承诺连续三遍，但固件日志只显示一次播放启动，说明模型曾夸大当前能力；repeat/loop 仍未实现。
- 用户询问队列容量时，助手曾错误回答可以放很多首且没有固定限制。实际实现只有一个待播放槽位。
- 用户询问播放历史时，助手正确说明当前不能查询历史；本轮不新增播放历史功能。
- 最近一轮播放期间观察到 free SRAM 约 124–126 KB，minimum free SRAM 约 20.8 KB。该数值仅记录为本轮日志观察，不替代此前提醒压力测试中约 14.8 KB 的历史最低观测。
- 本轮未发现音乐播放、唤醒暂停、换歌或提醒仲裁出现新的功能性回归。

### 验收状态

上述限制已写入 MCP 工具描述，属于对模型的行为引导，不是硬性运行时限制。必须在设备上继续验证模型是否遵守：指定歌曲先查本地曲库、队列容量回答最多一个待播放请求、重复播放请求不承诺循环。未完成该轮实机复测前，不将模型行为标记为最终通过。

本节不修改 MusicPlayer、Application 音频仲裁、提醒状态机、PCM 播放或服务器代码。
