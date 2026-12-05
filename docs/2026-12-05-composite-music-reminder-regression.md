# 2026-12-05 复合音乐提醒功能回退故障记录

## 1. 故障现象

用户提出复合提醒，例如：

> 一分钟后提醒我活动身体，然后播放《彩云追月》。

预期行为是：创建一条复合提醒任务；到期后先播报提醒内容，再自动播放指定歌曲。歌曲播放不应依赖用户是否确认提醒完成。

此前该功能已经实现并正常工作，但后续代码调整造成行为回退，出现过提醒内容丢失、复合任务被拆分，以及音乐提醒绕过语音提醒流程等问题。

## 2. 历史实现与根因

通过 Git 历史核查，确认原有成熟实现已经具备正确的处理链路：

- 历史提交 `db188016` 的说明为 `start music alarms after reminder speech`。
- 更早的提醒实现（包括 `0de7d584`）采用一条 `action=play_music` 复合任务，同时保存提醒文本和精确的 `song_id`。
- 到期后进入统一提醒流程：提示音之后播报保存的提醒文本两遍；第二遍 TTS 成功结束后，直接启动音乐播放。
- 音乐提醒不进入普通提醒的用户确认/回应流程；普通 `action=speak` 提醒仍保留原来的回应处理。

本次回退由两处后续改动引起：

### 根因 A：复合提醒被提示词引导为两条任务

提交：

`43546771f0576902de5189124ca911d5a6d75add`

该提交修改了 `main/reminder/reminder_tools.cc` 的创建工具提示词，使复合请求可能被拆成独立的 `speak` 和 `play_music` 两条任务。这与原先单条复合任务的设计不一致，可能造成任务分裂、提醒或歌曲被单独取消等问题。

### 根因 B：音乐提醒绕过了语音提醒流程

提交：

`1294409d1dfb6a5126b025a01f9dbd478a89049a`

该提交在 `Application::StartReminderPlayback()` 中增加了针对 `kPlayMusic` 的直接分派，使音乐提醒直接交给 MusicPlayer，跳过原有的提示音和 TTS 提醒流程，导致提醒文本无法按预期播报。

原有的 `HandlePcmTtsFinished()` 音乐提醒后置播放分支仍然存在；真正的问题是前面的任务创建约定和到期执行入口偏离了原设计。

## 3. 修复内容

### 修复 A：恢复统一提醒播报入口

提交：

`e1f5ba71625418895422c8059bcf4fa5026daf66`

文件：`main/application.cc`

- 删除 `StartReminderPlayback()` 中将 `kPlayMusic` 直接交给 MusicPlayer 的绕行分支。
- `play_music` 任务重新进入统一提醒流程。
- 保留原有提示音、提醒 TTS 两遍播报流程。
- 由 `HandlePcmTtsFinished()` 在第二遍提醒 TTS 成功结束后启动该任务保存的歌曲。
- 音乐提醒不进入普通提醒的用户回应监听流程。

### 修复 B：恢复单条复合任务约定

提交：

`e03a10f0e4342c7f979d2d5def446235da07ecee`

文件：`main/reminder/reminder_tools.cc`

- 明确复合提醒只创建 ONE 条复合任务。
- 任务使用 `action=play_music`，同时保存提醒文本和精确 `song_id`。
- 不额外创建独立的 `action=speak` 任务。
- 明确执行顺序：到期后提示音、提醒文本播报两遍、随后自动播放指定歌曲。
- 歌曲播放不依赖用户确认提醒完成。
- 提醒文本应表达实际提醒事项，例如“该活动身体了”，不能只写“播放彩云追月”。
- 同步修正取消工具提示词，避免将复合音乐提醒错误理解为两条任务。

## 4. 2026-12-05 真机验证

测试指令：

> 那你一分钟后提醒我活动身体，然后播放彩云追月。

### 4.1 创建结果

设备日志：

```
Reminder: create args: type=relative trigger_unix=0 delay_seconds=60 hour=-1 minute=-1 day_offset=-1 date=0000-00-00 weekday=0 action=play_music song_id=7ef56e8838af7338 text=该活动身体了
Reminder: Created reminder 167 (relative): 该活动身体了
```

确认只创建了一条任务 167，任务类型为 `play_music`，提醒文本和歌曲 ID 均正确保存。

### 4.2 到期与对话避让

```
Reminder: Reminder 167 is due
Application: Delivering reminder 167 in the post-response listening gap
Application: Queuing reminder 167
```

提醒到期时没有打断当前对话，而是在对话结束后的监听空档交付。

### 4.3 两遍提醒播报

```
Application: Speaking reminder 167
PcmTtsPlayer: PCM TTS session 1 finished: success
Application: First reminder announcement finished; repeating in 2 seconds
Application: Starting second reminder announcement for 167
Application: Speaking reminder 167
PcmTtsPlayer: PCM TTS session 2 finished: success
```

确认两遍提醒 TTS 均成功完成。

### 4.4 自动播放歌曲并完成任务

```
Application: Accepted music alarm 167: 彩云追月 (7ef56e8838af7338)
AudioService: PCM playback started: 24000 Hz / 1 channel, playback id 1
MusicPlayer: Playing 彩云追月 from PCM byte 0
Application: Music alarm PCM playback started: reminder=167 session=1 song=7ef56e8838af7338
Reminder: Automatic music reminder 167 completed
```

确认第二遍提醒 TTS 成功后，系统自动启动 MusicPlayer，播放指定 PCM 歌曲，并自动完成音乐提醒任务。整个过程没有等待用户确认。

## 5. 验证结论

本次真机日志验证通过：

- 单条复合任务创建正确。
- 提醒文本和精确歌曲 ID 保存正确。
- 提醒到期不打断正在进行的对话。
- 提醒播报两遍成功。
- 第二遍播报结束后自动启动指定 PCM 歌曲。
- 音乐播放不依赖用户确认。
- 音乐提醒自动完成。

**本次复合音乐提醒回退故障已修复并通过真机验证。**

## 6. 后续维护注意事项

1. 不要把一个复合音乐提醒重新拆成独立的 `speak` 和 `play_music` 两条任务；应保持单条 `action=play_music` 任务同时保存提醒文本和歌曲 ID。
2. 不要在 `StartReminderPlayback()` 中让 `kPlayMusic` 绕过统一提醒播报流程直接启动 MusicPlayer。
3. 音乐提醒的后置播放入口是 `HandlePcmTtsFinished()`：第二遍提醒 TTS 成功完成后再启动音乐。
4. 普通语音提醒和复合音乐提醒的完成逻辑不同：普通提醒仍按既有规则等待用户回应；复合音乐提醒播报后自动播放歌曲，不等待用户确认。
5. 修改提醒流程前，先检查历史提交和现有调用链，优先恢复已经验证过的实现，避免另起一套配对任务或延迟机制。
6. 本次验证证明了上述复合提醒链路；不要据此推断所有其他提醒场景均已完成测试。

## 7. 本次相关提交

- 历史正确实现参考：`db188016`、`0de7d584`
- 引入回退的改动：`43546771f0576902de5189124ca911d5a6d75add`、`1294409d1dfb6a5126b025a01f9dbd478a89049a`
- 恢复与修复：`e1f5ba71625418895422c8059bcf4fa5026daf66`、`e03a10f0e4342c7f979d2d5def446235da07ecee`
