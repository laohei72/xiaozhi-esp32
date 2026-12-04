# 音乐闹钟与现有提醒系统集成设计

- 日期：2026-12-04
- 目标分支：`feature/music-playback`
- 设计基线：`9f6173959ea32528a998a50010f142a7bb6ccfb4`
- 状态：设计稿；尚未实施
- 范围：在现有 ReminderManager / MusicPlayer 上增加“到期后播放指定歌曲”的提醒动作，不新建定时器、播放器或存储子系统。

## 1. 背景与目标

当前提醒 MCP 创建任务时只保存自然语言播报文本和时间计划。提醒到期后，Application 播放 Ding 与两遍 TTS，随后统一进入回应监听。因此，用户说“明天早上 7 点提醒我起床并播放卡农”时，现有系统只会播报“播放卡农”，不会执行音乐动作。

目标是让一个提醒任务可选择：
- `speak`：普通语音提醒，保持当前完整行为。
- `play_music`：先播报提醒，再启动指定曲目；不进入普通提醒回应监听。

必须保留现有提醒调度、LittleFS 持久化、音乐播放器、音乐计划、音乐历史、音频仲裁及普通提醒回应确认行为。

## 2. 当前实现基线（只读审查）

### 2.1 提醒创建和持久化
- MCP `self.reminders.create` 通过 `BuildScheduleFromProperties()` 生成时间计划，再调用 `ReminderManager::CreateReminder()`。
- ReminderManager 管理 relative / absolute / daily / weekly 任务。
- 提醒任务保存在 LittleFS `/reminders/tasks.json`，采用原子写入。
- 当前 JSON 根版本为 1；任务字段包含 id、text、type、state、trigger 时间、重试信息及周期时间字段。
- `ReminderManager::OnPlaybackFinished()` 与回应解析流程维护到期任务状态；回应完成会触发一次性任务完成或周期任务下一次时间计算。

### 2.2 到期播放流程
- Application 主任务的提醒 tick 检查到期任务。
- 到期任务在设备允许时进入 Ding / PCM TTS 播报流程。
- 两遍播报完成后，`HandlePcmTtsFinished()` 调用 `StartReminderResponseListening()`。
- 该监听是普通提醒专用行为。音乐动作不能进入该分支，否则音乐会被错误地挂起，等待用户回应。

### 2.3 音乐播放
- `MusicLibraryClient` 从音乐服务器读取歌曲列表，提供稳定的 song_id、标题、URL、大小及曲目时长。
- 当前曲库协议校验格式为 24kHz、单声道、pcm_s16le。
- `Application::MusicMcpControl()` 是音乐 MCP 控制入口；音乐播放器由 Application 主任务统一仲裁。
- 播放计划、暂停恢复、提醒插播、对话中断及 MusicHistoryManager 已经实现并通过现有实机测试。
- 音乐闹钟应通过现有 Application 音乐启动路径启动，不应直接从 ReminderManager 调用 MusicPlayer。

## 3. 数据模型设计

建议在 `ReminderTask` 增加可选动作字段：

| 字段 | 类型 | 默认值 | 含义 |
|---|---|---|---|
| action | enum/string | speak | `speak` 或 `play_music` |
| song_id | string | 空 | `play_music` 必填；来自当前曲库的准确 ID |

约束：
1. `action=speak` 时 song_id 必须为空或忽略。
2. `action=play_music` 时 song_id 必须非空且长度受限；创建时必须匹配曲库中真实歌曲。
3. 不把歌曲标题当作唯一标识，标题仅用于确认与播报。
4. 暂不把 playlist、repeat_count、loop 放进提醒任务；首版只支持单首歌一次播放。音乐本身仍可沿用现有播放计划功能，但闹钟不扩展其参数。
5. 任务的调度类型仍由原有 relative / absolute / daily / weekly 字段决定。

建议 JSON 示例：

```json
{
  "id": 143,
  "text": "该起床了，现在为你播放卡农",
  "type": "absolute",
  "state": "pending",
  "action": "play_music",
  "song_id": "canon-001"
}
```

以上 song_id 仅为格式示意，实施时必须使用曲库实际返回值。

## 4. MCP 交互设计

### 4.1 创建
扩展 `self.reminders.create`，增加可选参数：
- `action`: `speak` 或 `play_music`，缺省为 `speak`。
- `song_id`: 仅 `play_music` 使用。

工具描述必须指导模型：
1. 用户要求“提醒并播放某首歌”时，先调用 `self.music.list`。
2. 若曲库状态为 loading，等待下一次列表查询；不能猜 song_id。
3. 按曲库返回结果确认唯一歌曲；有同名多版本时向用户澄清。
4. 创建前确认歌曲确实存在；如果歌曲不在曲库，明确告知并不创建音乐闹钟。
5. 普通提醒始终不传动作参数，默认 `speak`。

### 4.2 查询、更新与回应
- `self.reminders.list` 应返回 action 和 song_id；对用户显示歌曲标题（如可从当前曲库解析），并保留 song_id 作为稳定关联。
- 更新提醒时，首版不允许把普通提醒直接改成音乐闹钟或反向改型；与当前“提醒类型不可变”原则一致。需要变更时取消旧任务并创建新任务。
- `self.reminders.respond` 对普通提醒维持现有 complete / snooze / cancel 语义。
- 音乐闹钟到期并成功启动音乐后，不进入 awaiting_response；该次提醒执行成功。用户之后停止歌曲属于音乐控制，不反向把已经成功触发的闹钟变为未完成。

## 5. 到期执行状态机

音乐动作与普通提醒共享到期调度和 TTS，但在 TTS 完成后分流：

```text
due task
  -> existing Ding
  -> existing first TTS
  -> existing repeat delay
  -> existing second TTS
  -> branch by task.action
       speak:
         -> existing OnPlaybackFinished(success)
         -> existing response listening
       play_music:
         -> validate song_id against current library
         -> request existing Application music start
         -> if start accepted:
              mark this occurrence successful
              do NOT start reminder response listening
            if start cannot be accepted:
              preserve task as retryable / due
              apply bounded retry delay
```

重要实现要求：
- 保持两遍 TTS 的现有行为，除非产品验收后另行决定音乐闹钟是否单播。
- 只在第二遍播报结束后执行音乐动作。
- TTS 被用户打断或发生播放错误时，不得误认为音乐闹钟已成功执行；沿用现有失败/重试策略。
- 不可在 TTS worker 线程直接启动 MusicPlayer；必须通过 Schedule 回到 Application 主任务。
- 音乐启动成功的判据应与现有 MusicPlayer 启动结果一致，不能仅凭 MCP 请求已排队就标记完成。
- 到期音乐闹钟应遵守现有音乐/提醒/对话优先级规则。若设备正忙，应等待 Application 当前会话结束，不可破坏当前音频 owner。
- 如果音乐已经在播放，闹钟动作应按明确策略处理。首版建议先暂停当前曲目并保存续播位置，再启动闹钟指定曲目；闹钟曲目结束后是否恢复被打断曲目，复用现有提醒中断恢复语义，但必须在实现前通过代码确认当前音乐仲裁状态变量的可组合性，并增加测试。用户手动 stop 必须覆盖自动恢复。

## 6. 周期提醒与完成语义

- 一次性音乐闹钟：成功启动指定歌曲后，完成该次任务并保留历史记录，遵循现有任务保留策略。
- 每日/每周音乐闹钟：成功启动本次歌曲后，调用现有周期任务完成/推进逻辑，生成下一次触发时间。
- 启动失败：不推进周期时间，不标记成功；按有界退避重试，防止忙循环。
- 设备重启：尚未到期的任务从 LittleFS 正常恢复；到期但未成功启动的任务应恢复为可重试状态。若设备在“音乐已经成功启动、提醒任务尚未完成持久化”的极短窗口重启，可能出现重复触发；需通过执行状态持久化顺序或幂等执行标记降低风险。
- 成功定义是“播放器已成功开始本次曲目会话”，不是“整首歌播放完成”。音乐历史另行记录播放完成/停止/中断。

## 7. 持久化兼容性与回滚

- 当前存储版本为 JSON version 1。首选兼容方案是增加可选字段，旧记录缺省 action 时解析为 `speak`，缺省 song_id 为空。
- 解析器必须对未知 action、缺失 song_id、超长 song_id 做安全处理；无效音乐动作不得退化为播报文本后误执行。
- 需要评估旧固件读入新任务并再次保存时是否会丢弃未知字段。若会，需在版本发布说明中明确：创建音乐闹钟后不要回滚到不支持该字段的旧固件，或采用明确的 JSON schema 版本迁移保护。
- 不擦除 LittleFS、不调整分区、不改提醒存储位置。
- 不修改现有提醒文本字段含义，旧提醒继续按普通提醒工作。

## 8. 失败处理

| 失败情况 | 处理 |
|---|---|
| 创建时曲库未加载 | 返回曲库 loading，要求再次查询，不创建 |
| song_id 不存在 | 拒绝创建或到期执行，不能替换成近似歌曲 |
| 到期时曲库刷新失败 | 优先使用已验证缓存；若无可靠缓存则重试，不误完成 |
| 音乐 HTTP/PCM 启动失败 | 保留可重试状态，记录日志，不进入回应监听 |
| TTS 第一遍/第二遍失败或被打断 | 不启动音乐，不标记成功 |
| 设备处于对话/音频忙碌状态 | 等待现有仲裁允许启动 |
| LittleFS 保存失败 | 不向 MCP 宣称创建/更新成功；保持现有原子写入错误语义 |

重试必须使用现有 retry/backoff 框架或统一策略，不允许每个主循环 tick 无间隔重试。

## 9. 实施拆分

### 阶段 A：数据结构和存储兼容
- 扩展 ReminderTask action/song_id。
- JSON 序列化、反序列化和默认值兼容。
- 更新 task 描述与 list 输出。
- 增加旧 JSON fixture 测试，验证不带新字段的旧任务仍为普通提醒。
- 暂不改到期执行路径。

### 阶段 B：MCP 创建与校验
- 增加 action/song_id 参数。
- 在工具描述中规定先查询曲库、使用准确 ID。
- 测试普通提醒创建路径完全不变。
- 测试无效歌曲 ID、loading 曲库和同名歌曲场景。

### 阶段 C：到期动作分流
- 在 Application 现有双遍 TTS 结束位置分流。
- 普通提醒完全保留现有回应监听。
- 音乐动作通过 Application 现有音乐启动方法执行。
- 成功后推进提醒任务；失败时保留并退避。
- 处理提醒到期时音乐正在播放、设备正在对话等仲裁场景。

### 阶段 D：实机回归
1. 一次性相对时间音乐闹钟。
2. 明天指定时间音乐闹钟。
3. 每日/每周音乐闹钟。
4. 普通提醒创建、双播、回应完成和稍后提醒。
5. 音乐正在播放时闹钟到期。
6. AI 对话期间闹钟到期。
7. 用户唤醒、打断、停止和恢复。
8. 音乐服务器离线/恢复。
9. 重启后未到期任务与历史任务恢复。
10. LittleFS 写入失败和重复触发边界。

## 10. 首版范围与明确不做事项

首版包括：
- 单首指定歌曲。
- 一次性、每日和每周调度；相对时间也沿用原提醒类型。
- Ding + 双遍语音播报。
- 播报后自动启动音乐。
- 使用现有音乐历史、暂停恢复及音频仲裁。

首版不包括：
- 闹钟播放歌单、多首队列、随机播放、循环播放。
- 新建闹钟定时器、独立播放器或独立存储。
- 服务器端定时播放。
- MP3 解码链路改造。
- 修改净水器或其他现有 MCP 功能。
- 更改普通提醒的回应确认语义。

## 11. 验收标准

- “明天早上 7 点提醒我起床并播放卡农”创建后，列表中能看到准确歌曲及时间。
- 到期先按现有流程播报两遍，随后自动播放指定歌曲，无需用户再次说“播放”。
- 普通提醒仍进入现有回应监听；“好”“知道了”不自动完成。
- 音乐历史记录该次播放，暂停/唤醒/对话/停止行为符合现有规则。
- 每日/每周任务成功执行后正确安排下一次。
- 失败不误完成、不丢任务、不高频重试。
- 重启后任务数据仍存在，不需要擦除或重新格式化 LittleFS。
- 当前已验收的音乐播放、播放列表、历史、提醒、净水器功能无回归。

## 12. 当前未决技术点（实施前必须核对）

1. `ReminderManager` 的状态转换 API 是否允许在音乐启动成功后安全完成任务，而不经过 awaiting_response。
2. 当前音乐提醒插播恢复标志与新音乐闹钟启动是否能组合；是否需要独立的“被闹钟替换的曲目”上下文。
3. 周期提醒完成 API 是否可从“音乐启动成功”回调调用，且保证先持久化再推进。
4. 音乐启动请求可能被排队时，如何区分“已接受”与“已真正开始”，以避免重复启动或提前完成。
5. 断电发生在音乐启动和提醒状态持久化之间时的幂等处理。
6. 旧固件读取新 JSON 并保存时是否保留未知字段。

这些问题需要在编码前通过当前代码调用链和测试确认；不得靠假设直接实现。

---
本设计文档仅定义方案。未授权或未执行固件代码修改、构建、烧录及 NVS/LittleFS 擦除。


## 13. 第二轮源码核查结果（2026-12-04）

本节根据设计基线分支的实际源码和现有 host tests 补充。仍为设计审查，不代表已实现。

### 13.1 自动完成接口：确认需要新增

当前 `ReminderManager::OnPlaybackFinished(id, kSuccess)` 固定将 `kPlaying` 转为 `kAwaitingResponse`；`ResolveReminderResponse()` 才会把一次性任务置为 `kCompleted`，或计算每日/每周下一次时间。

建议新增专用方法，例如 `CompleteAutomaticAction(id, out_error)`：
- 只允许目标任务处于 `kPlaying`，防止重复完成或错误状态推进。
- 一次性任务置为 `kCompleted`，清理重试字段。
- 每日/每周任务复用 `ComputeNextTrigger()`，使用 `max(last_fired_unix, NowUnixSeconds())` 计算下一次，更新为 `kPending` 并保持 `recurring_active=true`。
- 在修改前保存原任务副本；`SaveLocked()` 失败时恢复原任务并返回 `storage-full`。
- 不经过 `kAwaitingResponse`，不占用用户回应通道。
- 不改变普通提醒现有 `OnPlaybackFinished()` 和 `ResolveReminderResponse()`。

### 13.2 音乐启动成功判据：确认必须等 StartedCallback

`MusicPlayer::Play()` 在主任务内同步返回的 bool 只表示参数通过、播放器不忙且 worker task 创建成功；此时播放器状态进入 `kOpening`。之后仍可能出现 HTTP、响应头、PCM 初始化或写音频失败。

`MusicPlayer::WorkerTask()` 在 `AudioService::BeginPcmPlayback()` 成功后才把状态改为 `kPlaying` 并触发 `StartedCallback`。因此：
- `Play()==false`：立即走提醒播放失败/退避。
- `Play()==true`：只表示已提交启动请求，不得完成提醒。
- StartedCallback 到达 Application 主任务后，才调用自动完成接口。
- 如果 worker 在 StartedCallback 之前失败，FinishedCallback 的失败结果应让该音乐闹钟回到可重试状态。
- StartedCallback 和 FinishedCallback 都从 worker 线程通过 `Schedule()` 回到主任务；需要保证同一 session 的事件顺序和 reminder_id/track_id 匹配，避免旧回调完成新任务。

注意：StartedCallback 表示 PCM 播放会话已经建立，不等同于整首歌曲播放完成；这正是闹钟动作应采用的成功定义。

### 13.3 周期提醒：计算逻辑可复用，调用入口不能复用原回应接口

`ResolveReminderResponse()` 的周期推进分支已经具备原子保存与失败回滚，可作为实现模板。音乐闹钟应由新自动完成接口复用 `ComputeNextTrigger()`，而不是伪造用户回应或把任务临时改为 awaiting_response。

`last_fired_unix` 在 `MarkPlaying()` 时记录，下一次时间应晚于本次触发；使用当前时间与 last_fired 的较大值，可避免任务延迟处理后把下一次排到过去。

### 13.4 音乐正在播放：首版建议“闹钟曲目接管，不自动恢复旧曲”

现有到期提醒处理会先暂停当前音乐，等音乐 worker drain 后才播放 Ding/TTS。暂停完成后，`MusicPlayer` 保存当前曲目与 PCM byte offset；但 `MusicPlayer::Play()` 可以在 paused 状态接受新曲目，并覆盖播放器当前曲目与续播 offset。当前没有可保存/恢复另一首旧曲目的 snapshot API。

音乐历史管理器的 `OnPlaybackStarted()` 在新曲目 ID 不同且上一条记录仍 active 时，会将上一条历史标记为 `replaced`。因此首版最稳妥的策略是：
- 到期时仍按现有规则暂停正在播放的旧曲。
- 音乐闹钟的指定曲目开始时，清除 `music_resume_after_interruption_`，明确不自动恢复被闹钟替换的旧曲。
- 新曲启动回调会让历史管理器把旧曲标为 `replaced`，并为闹钟歌曲建立正常历史记录。
- 用户手动 stop 仍然优先，不得触发自动恢复。

如果产品要求闹钟歌曲结束后恢复旧曲，需要单独设计 MusicPlayer 的 playback snapshot / resume-from-offset API，并做专门的状态与历史测试；不应在首版偷偷复用现有单曲续播标志。

### 13.5 重启与“恰好一次”：只能保证可恢复，不能保证严格 exactly-once

`MarkPlaying()` 在 Ding/TTS 开始前将状态持久化为 playing；启动时 `ReminderManager::Init()` 会把 playing 恢复为 due。音乐启动回调到达后再持久化自动完成，中间存在设备突然断电的窗口。

跨 LittleFS 状态写入与 I2S/PCM 音频输出没有共同事务，因此无法保证严格 exactly-once。首版采用 at-least-once：
- 播放前持久化 playing，确保未执行的任务不会丢失。
- PCM StartedCallback 后持久化完成/周期推进。
- 如果在实际开始播放后、完成状态持久化前断电，重启后允许该次音乐闹钟再次触发。
- 日志记录 reminder_id、song_id、session_id，便于识别重复触发。
- 不应提前在音乐启动请求排队时标记完成，否则启动失败会丢失闹钟。

### 13.6 JSON 兼容与回滚：新固件兼容旧任务，旧固件回滚不保留新字段

当前存储 JSON version 为 1。解析器只读取已知字段，缺少字段会使用默认值；序列化器只写出已知字段。
- 新固件给旧任务补默认 `action=speak`，可保持旧任务兼容。
- 若新固件把 `action` / `song_id` 写进 version 1 JSON，旧固件解析时会忽略未知字段；一旦旧固件再次保存任务文件，会把未知字段丢掉。
- 因此“旧固件读取新文件”不代表“回滚后数据安全”。创建音乐闹钟后，回退到不支持音乐动作的固件可能使任务退化为普通提醒。
- 首版发布说明必须明确这一回滚限制；不擦除 LittleFS，不改变分区。
- 解析时遇到未知 action 或缺少 song_id，必须拒绝该音乐动作/隔离任务并记录错误，不能静默退化为普通提醒。
- 如果未来需要支持任意新旧固件双向回滚，需另行设计独立兼容存储协议；本次不扩展。

### 13.7 曲库与 MCP 注册耦合

当前 `RegisterReminderTools()` 只接收 `ReminderManager&`，而 `RegisterMusicTools()` 单独注册音乐工具；`Application::MusicMcpList()` 负责异步加载曲库并填充 Application 缓存。创建音乐闹钟需要真实 song_id 校验，因此不能仅在 ReminderManager 内完成。

实施时建议由 Application 提供一个窄的歌曲查找/验证回调，注入 ReminderTools；或者将音乐闹钟创建工具注册为 Application 方法。不要让 ReminderManager 直接依赖 MusicLibraryClient、HTTP 或 Application。若曲库正在加载，应返回 loading 并要求 MCP 再次查询；不得猜测 ID。到期时应重新确认曲库元数据仍可用，不能把缓存缺失当作歌曲不存在。

### 13.8 现有 host tests 可复用

仓库已有 `scripts/tests/test_reminder_manager.py`：
- 将生产 `reminder_manager.cc` 原样编译到 host stub 环境。
- 使用可控单调时钟/墙上时钟检查调度、到期、回应、每日/每周周期、重启恢复和存储失败回滚。
- 已有测试覆盖 `playing` 重启后恢复为 `due`、周期提醒下一次时间和保存失败回滚。

目前未发现针对 `MusicPlayer` / Application 音乐闹钟交叉流程的 host 测试。实施阶段应扩展 ReminderManager host 测试，覆盖自动完成、周期自动推进、重复调用拒绝和存储失败回滚；另增加可测试的 Application 音乐闹钟状态逻辑，覆盖 Play 接受但 StartedCallback 前失败、StartedCallback 后自动完成、旧 session 回调、音乐正在播放时接管等情况。

## 14. 修订后的首版行为约定

根据源码限制，首版建议明确采用以下行为：
1. 音乐闹钟到期时，现有音乐先暂停；闹钟曲目启动后接管播放器，旧曲不自动恢复，并在音乐历史中标记为 `replaced`。
2. 只有音乐播放器 StartedCallback 确认 PCM session 建立后，提醒才自动完成/推进周期时间。
3. 播放器启动失败时提醒仍可重试；不会因 `Play()` 返回 true 就误完成。
4. 设备在音乐已经开始、自动完成尚未持久化的极短窗口断电，允许重启后再次触发；这是 at-least-once 的明确取舍。
5. 创建音乐闹钟前必须通过当前曲库取得并校验准确 song_id；到期执行仍需验证歌曲元数据。
6. 普通提醒继续走原回应确认流程，所有现有提醒、音乐计划、音乐历史、净水器功能保持原样。
