# Music playback history design

Date: 2026-12-04
Branch: feature/music-playback

## Goals

Add a durable, queryable history for music playback without changing the existing MusicPlayer PCM/HTTP implementation, playback-plan sequencing, or Application audio arbitration semantics.

- Keep at most the newest 100 records.
- Store history as a separate LittleFS file: `/reminders/music_history.json`.
- Reuse the already-mounted `reminders` LittleFS partition; do not resize partitions, format storage, erase NVS, or modify `/reminders/tasks.json`.
- Add `self.music.history` as a read-only MCP tool.
- A pause/resume sequence remains one logical play record.
- Wake-word conversations and reminder interruptions pause a track; they do not finish its history record.

## Record schema

Each record contains:

- `id`: monotonically increasing local history ID.
- `song_id`, `title`: exact metadata from the local music library.
- `started_at`, `ended_at`: Unix seconds (0 when wall clock is not trusted).
- `duration_ms`: accumulated time in active playback segments; paused time is excluded.
- `result`: one of `completed`, `stopped`, `failed`, `replaced`, or `interrupted_by_reboot`.

The JSON document has a version field and a records array. Unknown versions, malformed JSON, duplicate IDs, or invalid record fields cause the history file to be rejected without formatting or modifying the LittleFS partition. A corrupt history file must not affect reminder loading.

## Event semantics

### Starting playback

- MusicPlayer reports a start event only after the HTTP response is validated and `AudioService::BeginPcmPlayback()` succeeds.
- Application schedules that event onto its main task.
- The first start event creates one logical history record and starts its active segment timer.
- A resume start event for the same paused track resumes the active segment timer; it does not create another record.
- If a track fails before PCM playback ever starts, the finish event creates a zero-duration `failed` record with `started_at=0`. This preserves visibility of failed attempts without claiming audio was heard.

### Pausing and resuming

- `kPaused` closes the current active segment and adds its elapsed monotonic time to `duration_ms`.
- The record remains active and is persisted.
- Subsequent resume events reopen a segment on the same record.
- Reminder interruption and voice conversation interruption use this same pause behavior. They do not create a new record or set a terminal result.

### Terminal results

- `kCompleted`: full track completed.
- `kStopped`: explicit user stop.
- `replaced`: a new play plan replaced this active/paused track.
- `failed`: HTTP, invalid response, audio, or task-start failure.
- `interrupted_by_reboot`: an active record was found on boot and could not have completed normally.

A terminal event closes any active segment, sets `ended_at`, persists the final record, and clears the in-memory active record. A stop issued while already paused must still close the active history record even though MusicPlayer has no worker callback left to deliver.

### Reboot recovery

- Persist the active record at start and every pause/resume boundary.
- On initialization, any record still marked active is converted to `interrupted_by_reboot`.
- If a trusted wall clock is available and the last segment was active at shutdown, add the elapsed wall-clock interval, capped by the track's declared duration when known. Otherwise retain the last safely accumulated duration.
- Persist the recovery result. History recovery failure is isolated from reminder storage and does not block music or reminders.

## Storage

- Use the existing LittleFS mount initialized by ReminderManager.
- Add generic, filename-restricted read and atomic-write helpers to the existing storage layer, or an equivalent shared helper, so the music history manager does not attempt to mount the same partition a second time.
- Use distinct paths: `/reminders/music_history.json` and `/reminders/music_history.tmp`.
- Atomic write sequence: write temp, flush/fsync, read back and compare, then rename over the history file.
- Never delete, rewrite, migrate, or otherwise mutate `tasks.json`.
- Bound file size and record count. Prune oldest terminal records before writing; never prune the active record.

## API

Add a read-only MCP tool `self.music.history`:

- Optional `limit` integer, default 20, maximum 100.
- Return newest-first records with title, start/end timestamps, actual played duration, and result.
- Return an empty list when no history exists.
- Report storage/parse errors clearly; never silently report an empty history when the file could not be read.
- Tool description must distinguish history from current `self.music.status`.

## Threading and ownership

- MusicPlayer callbacks execute on its worker task. They must only capture event data and call `Application::Schedule()`; no LittleFS or cJSON work runs on the player worker.
- MusicHistoryManager is owned by Application and all mutations/queries run on the Application main task.
- A MusicPlayer start callback is emitted after PCM begins, for both Play and Resume. The initial start creates the record; Resume only reopens its active segment.
- Finish callbacks are serialized after their corresponding start callback by the same worker's Schedule order.

## Implementation and verification

1. Add generic same-mount LittleFS file access without changing reminder paths or behavior.
2. Add MusicHistoryManager with bounded versioned JSON, atomic persistence, recovery, pruning, and query snapshots.
3. Add MusicPlayer start callback for Play and Resume; preserve existing finish callback contract.
4. Wire Application start/pause/complete/stop/failure/replacement events, including stop while paused.
5. Register `self.music.history` and update `self.music.status` description.
6. Build in the user's ESP-IDF 6.1.1 environment before flashing.
7. Hardware tests:
   - one normal completed song;
   - pause/resume several times, then complete: exactly one record;
   - wake-word/voice interruption and resume: exactly one record, paused time excluded;
   - reminder interruption and resume: exactly one record;
   - stop while playing and stop while paused;
   - replace a paused/active track with a new play request;
   - failed HTTP request before PCM starts: failed zero-duration record;
   - reboot during playback: recover as interrupted_by_reboot;
   - exceed 100 records: retain newest 100;
   - reminder tasks and completed reminder history remain unchanged after music-history writes.

## Non-goals

- No changes to the music server or PCM format.
- No changes to reminder task schema, reminder state machine, or reminder partition size.
- No persistence/resumption of active playback plans after reboot.
- No new music queue or `next` command.


## Implementation status (2026-12-04)

### Implemented in `feature/music-playback`

- Added `MusicHistoryManager` with versioned JSON storage and a 100-record retention limit.
- Added a separate `/reminders/music_history.json` file and `music_history.tmp` atomic-write path on the already-mounted LittleFS filesystem. The reminder `tasks.json` path and schema are unchanged; no partition changes or formatting were introduced.
- Added MusicPlayer start callbacks for both Play and Resume. They fire only after HTTP validation and successful `BeginPcmPlayback()`.
- Added Application-main-task event handling for start, pause, completion, stop, failure, and replacement. Worker callbacks only schedule data into the main task.
- Pause/resume segments contribute to one logical record. The duration counter excludes paused time and is capped at the track's declared duration.
- History records include separate counts for reminder interruptions, voice-conversation interruptions, and manual pauses. These events do not set a terminal result.
- Added recovery of unfinished records as `interrupted_by_reboot`; when trusted wall time is available, the final active segment is estimated and capped by track duration.
- Added zero-duration `failed` records for HTTP/audio failures that occur before PCM playback begins.
- Added `self.music.history` (newest first, default 20, maximum 100) and interruption counters in its response.
- Added explicit finalization for user stop and plan replacement while a track is already paused, where no worker finish callback remains.

### Not yet verified

- No local ESP-IDF build has been run for this history implementation yet.
- No firmware has been flashed for this phase.
- All LittleFS persistence behavior, including recovery after power loss and retention at 100 entries, remains unverified on hardware.
- The previous music playlist/repeat acceptance remains the last hardware-verified baseline; this history implementation must not yet be treated as build- or device-verified.

### Required next checks

1. Pull the latest branch and compile with the user's ESP-IDF 6.1.1 environment.
2. Resolve compile errors before flashing; do not erase or reformat the reminders partition.
3. On hardware, verify one completed track, multiple pause/resume segments, conversation interruption, reminder interruption, stop while playing, stop while paused, plan replacement, and failed HTTP playback.
4. Verify `self.music.history` returns correct newest-first records and interruption counters.
5. Reboot during an active track and confirm it is marked `interrupted_by_reboot`.
6. Generate more than 100 records and confirm only the newest 100 remain.
7. Compare reminder tasks before/after history writes and confirm they remain unchanged.


## 实机验收补充（2026-12-04，后续结果覆盖上文“Not yet verified”状态）

本节记录历史功能完成本地编译、烧录后的实际验证。早期“Not yet verified”段落保留为开发过程记录；当前验收状态以本节为准。

### 已完成的验证

- 用户本地 ESP-IDF 6.1.1 构建成功，固件已烧录到 ESP32-S3。
- `self.music.history` 已注册，语音侧调用能够返回历史记录。
- 正常播放完成的曲目能够记录为 `completed`。
- 用户停止播放能够记录为 `stopped`。
- 播放失败记录能够显示为 `failed`。
- 重启时仍处于 active 的记录能够恢复为 `interrupted_by_reboot`；实际历史查询中已观察到该结果。
- 音乐在唤醒对话、提醒流程中暂停并恢复时，沿用同一条逻辑播放记录，不因恢复另建一条记录。
- 历史能够显示提醒中断、对话中断和用户手动暂停计数。
- 实际查询返回7条记录，按最新优先展示歌曲标题和结果；查询完成后继续播放新曲并创建新历史记录。
- 上述测试期间，音乐播放、语音唤醒和净水器后台重试能够并行运行。

### 仍未完成的压力/故障验收

- 超过100条记录时，是否始终只保留最新100条，尚未专门压测。
- LittleFS 写入期间突然断电、文件系统损坏、存储空间耗尽等极端场景，尚未完整测试。
- 尚未做逐条比对以证明大量音乐历史写入前后提醒任务文件字节级不变；代码采用独立文件和独立接口，实机提醒功能正常，但不将其等同于破坏性故障测试。
- `interrupted_by_reboot` 已在历史中观察到，但不同断电时点和系统时间不可信时的时长估算边界仍待补测。

因此，音乐历史的常规记录、查询、停止/完成/失败结果及重启中断恢复已通过基础实机验收；100条保留上限和极端存储故障恢复仍属于待验证项目。
