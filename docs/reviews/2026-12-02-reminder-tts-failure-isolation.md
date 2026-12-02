# 提醒 TTS 故障隔离代码审查

- 日期：2026-12-02
- 仓库：`laohei72/xiaozhi-esp32`
- 审查分支：`feature/water-purifier-voice-control`
- 审查基准：`06f3a1819e2f023232d7140c011ec0ed94accb55`
- 范围：百度 / Azure 提醒 TTS 的配置缺失、初始化、PCM 播放器、完成回调与提醒状态处理。
- 本次仅审查并记录结论；没有修改固件代码，没有编译、烧录或擦除 NVS。

## 1. 结论摘要

当前代码具备**配置缺失时的局部失败处理**：百度 AK/SK 缺失会在 TTS source 的 `Open()` 阶段返回 `kApiKeyMissing`；PCM worker 在打开 AudioService PCM 会话之前先执行 source prepare，因此该错误不会进入 PCM 数据写入阶段。错误经完成回调回到 Application 后，提醒任务会回到 `kDue`，不会被标记为等待用户确认或完成。

启动路径没有发现百度 AK/SK 是小智 Application 初始化的前置条件。TTS 串口控制台初始化失败也有继续正常启动的处理。

但目前不能宣称完全隔离：提醒 TTS 与原有 AI 对话仍共用 AudioService、设备状态机和 Application 主事件循环。启动提醒 PCM session 时会切换设备到 `Speaking`；PCM player busy 期间原有服务器音频包会被丢弃。对于缺失密钥这种快速失败，影响窗口预计较短；对于 DNS、TLS、Token 或语音请求超时，实际影响尚未验证。

**审查结论：代码层面支持“百度凭据缺失不阻止小智启动、提醒播放失败不完成任务”；尚未证明所有运行时故障均不会影响主体对话。**

## 2. 启动初始化检查

检查文件：
- `main/main.cc`
- `main/application.cc`

观察结果：

1. Application 初始化与正常启动不要求先成功调用百度 TTS。
2. 没有发现启动时强制验证百度 AK/SK 的路径。
3. TTS 串口控制台初始化失败时记录警告并继续正常 Application 启动。
4. 因此，从已检查的启动调用路径看，百度凭据缺失不是主体启动的硬依赖。

## 3. 百度凭据缺失处理

检查文件：
- `main/application.cc`
- `main/reminder/baidu_tts_source.cc`
- `main/settings.cc`

百度配置加载从 `reminder` Settings 命名空间读取：
- `tts_api_key`
- `tts_secret_key`
- `tts_voice`

`BaiduTtsSource::Open()` 在发起 Token 请求之前检查配置加载结果及 AK/SK 是否为空。任一凭据缺失时返回：

```cpp
PcmTtsPlayer::Error::kApiKeyMissing
```

因此凭据为空时不会继续请求百度 Token，也不会发起语音合成请求。

Azure source 采用类似的局部检查：Key 或 Region 缺失时返回 `kApiKeyMissing`。本次审查没有对 Azure 端到端行为做实机验证。

## 4. PCM 播放器失败路径

检查文件：
- `main/reminder/pcm_tts_player.cc`
- `main/application.cc`

关键执行顺序：

1. PCM worker 调用 source 的 prepare callback。
2. prepare 返回非成功错误时，直接调用 `FinishSession()` 并结束 worker。
3. 只有 prepare 成功后，才调用 `AudioService::BeginPcmPlayback()`。
4. `FinishSession()` 将播放器状态复位、释放 reader / prepare / callback，并在 worker 线程执行 source close callback，随后通知完成回调。

因此，凭据缺失发生在 PCM session 真正打开之前，不会写入 PCM 数据，也不会留下已开始的 AudioService PCM 播放会话。

## 5. Application 完成回调与提醒状态

检查文件：
- `main/application.cc`
- `main/reminder/reminder_manager.cc`

`HandlePcmTtsFinished()` 将 worker 线程回调通过 `Schedule()` 切回 Application 主任务处理。

对提醒任务：
- 播放成功：`OnPlaybackFinished(id, kSuccess)`，状态进入 `kAwaitingResponse`。
- 播放取消：任务保持活动状态；一次性任务回到 `kDue`，周期任务回到 `kPending`。
- 其他播放错误（包括 `kApiKeyMissing`）：任务回到 `kDue`。

失败后还会设置提醒重试时间，避免立即连续重试。没有发现凭据缺失会被当成成功播放的代码路径。

## 6. 仍需验证的共享资源边界

提醒 TTS 和原有 AI 对话不是完全独立的运行时资源：

1. 两者共用 `AudioService`。
2. `StartPcmTtsSession()` 会将设备状态切换为 `kDeviceStateSpeaking`。
3. PCM player busy 期间，Application 对服务器音频包有丢弃处理，以避免与 PCM 播放混流。
4. PCM 结束回调负责恢复设备状态、显示和省电级别。
5. 百度网络请求发生在 PCM worker，但请求阻塞时仍会占用该 worker 和相关网络资源；具体是否影响主体对话的网络、状态机或音频时序，不能仅凭当前静态代码审查下结论。

特别需要实测：百度请求超时或 TLS 卡住时，主体对话是否仍能正常收发音频；以及提醒失败回调是否在所有错误路径都能按预期恢复设备状态。

## 7. 后续故障注入测试计划

不直接删除设备 NVS 中的真实密钥。使用测试构建或可控配置注入模拟以下情形：

| 场景 | 验证重点 |
|---|---|
| AK 缺失 | 不发 Token 请求；设备正常启动和对话 |
| SK 缺失 | 不发 Token 请求；设备正常启动和对话 |
| AK、SK 同时缺失 | 提醒失败回到 Due；不标记完成 |
| Token 请求 HTTP 错误 | 失败回调、资源清理和主体对话 |
| 百度 TTS HTTP / TLS 失败 | 网络错误恢复、设备状态恢复 |
| 请求超时期间正常 AI 对话 | 主体上行、下行、唤醒和状态机不受持续影响 |
| 提醒到期时 AI 正在回答 | 回答、提醒插播、失败后的继续监听均正确 |
| 恢复有效凭据 | 后续提醒可正常播报，原提醒任务仍保留 |

建议重点记录：
- Application / StateMachine 状态变化
- BaiduTts / PcmTtsPlayer 错误与 session 完成日志
- AudioService PCM begin / end / abort
- 提醒任务状态及持久化结果
- 故障前后正常 AI 对话的上行、下行音频是否连续

## 8. 本次审查边界

- 本次为静态代码审查，不是故障注入测试。
- 没有清除或修改设备中的百度 AK/SK。
- 没有验证百度服务端异常、DNS、TLS 超时下的实机行为。
- 没有修改任何固件源代码。
- 没有编译或烧录固件。
- 本文记录的是审查时分支基准 `06f3a1819e2f023232d7140c011ec0ed94accb55` 的结论；后续代码变更应重新核对相关调用链。
