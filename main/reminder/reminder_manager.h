#ifndef REMINDER_MANAGER_H_
#define REMINDER_MANAGER_H_

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// OnPlaybackFinished() reports the outcome of a reminder utterance with the enum the PCM player
// already uses, so Application forwards its finished callback without a translation table.
#include "pcm_tts_player.h"

enum class ReminderType {
    kRelative,  // 相对时间：delay_ms 后触发
    kAbsolute,  // 绝对时间：trigger_unix 触发
    kDaily,     // 每天：每天 hour:minute 触发
    kWeekly,    // 每周：每周 weekday 的 hour:minute 触发
};

enum class ReminderState {
    kPending,    // 等待执行（未到期）
    kDue,        // 已到期，等待播放
    kPlaying,    // 正在播放
    kAwaitingResponse, // 播报完成，等待用户明确回应
    kCompleted,  // 已完成
    kCancelled,  // 已取消
    kPaused,     // 自动重播次数耗尽，等待用户主动处理
};

enum class ReminderAction {
    kSpeak,      // 普通语音提醒
    kPlayMusic,  // 播报后播放指定网络曲库歌曲
    kPlayTfMusic, // 播报后播放指定 TF 卡目录曲目
    kUnsupported, // Future/invalid action retained but never executed
};

struct ReminderTask {
    uint32_t id = 0;                 // 1 起单调递增，0 无效
    std::string text;                // UTF-8，≤120 字节
    ReminderType type = ReminderType::kRelative;
    ReminderState state = ReminderState::kPending;
    ReminderAction action = ReminderAction::kSpeak;
    std::string song_id;              // kPlayMusic 时必填，使用音乐服务器曲库 ID
    int tf_folder = 0;                 // kPlayTfMusic 时必填，TF 卡目录编号 1-99
    int tf_track = 0;                  // kPlayTfMusic 时必填，目录内曲目编号 1-255
    bool recurring_active = false;   // 周期任务本身是否仍有效；一次性任务恒为 false
    uint64_t trigger_ms = 0;         // 相对时间任务：esp_timer_get_time()/1000 + delay_ms
    int64_t trigger_unix = 0;        // Unix deadline: relative (when clock is synced), absolute/daily/weekly
    uint64_t created_ms = 0;         // 创建时的 esp_timer_get_time()/1000
    uint64_t retry_not_before_ms = 0; // 仅运行期：超时/稍后提醒的重播门限，不持久化
    uint8_t retry_count = 0;           // 自动重播次数，持久化到提醒存储
    int64_t last_fired_unix = 0;     // 最近一次触发完成的 Unix 秒，0 表示从未触发
    // 周期规则参数
    int daily_hour = 0;      // 0-23，kDaily 用
    int daily_minute = 0;    // 0-59，kDaily 用
    int weekly_weekday = 0;  // 0=周日…6=周六，kWeekly 用
    int weekly_hour = 0;
    int weekly_minute = 0;
};

/**
 * Owns the reminder tasks: create, list, update, cancel, due detection, recurring schedules and
 * LittleFS persistence with one-time migration from the legacy NVS key "reminder_tasks/tasks_v1".
 *
 * It never plays audio, holds no Application pointer and never calls Schedule(). The main task
 * drives it from the clock tick and feeds PCM playback results back through
 * OnPlaybackFinished(). Every public method takes the internal mutex, so MCP tool callbacks and
 * the main task may call it concurrently.
 *
 * State transitions:
 *  kPending -[trigger time reached]-> kDue -[MarkPlaying]-> kPlaying
 *  kPlaying -[OnPlaybackFinished(kSuccess), speak]-> kAwaitingResponse
 *  kPlaying -[network music PCM start or TF-card command accepted]-> kCompleted (one shot) / kPending (recurring)
 *  kAwaitingResponse -[explicit complete]-> kCompleted (one shot) / kPending (recurring)
 *  kAwaitingResponse -[snooze or response-processing timeout]-> kDue (retried after a delay)
 *  kPlaying -[OnPlaybackFinished(other)]-> kDue
 */
class ReminderManager {
public:
    ReminderManager();
    ~ReminderManager();

    ReminderManager(const ReminderManager&) = delete;
    ReminderManager& operator=(const ReminderManager&) = delete;

    // Restores tasks from LittleFS (migrating the legacy NVS value once) and settles tasks that expired while off.
    // Relative tasks use a persisted Unix deadline across reboots; legacy tasks without one are re-armed.
    void Init();

    // Creates a task and returns its id (> 0), or 0 with out_error set to one of:
    // empty-text, text-too-long, task-limit-reached, time-not-synced, invalid-time, invalid-action.
    uint32_t CreateReminder(const std::string& text, ReminderType type, uint64_t delay_ms,
                            int64_t trigger_unix, int hour, int minute,
                            int day_offset, int year, int month, int day,
                            int daily_hour, int daily_minute,
                            int weekly_weekday, int weekly_hour, int weekly_minute,
                            std::string& out_error, ReminderAction action = ReminderAction::kSpeak,
                            std::string song_id = {}, int tf_folder = 0, int tf_track = 0);

    // Updates only supplied fields, preserves the task type, and returns it to kPending.
    // Schedule fields must match the existing type; daily/weekly schedule changes are unsupported.
    bool UpdateReminder(uint32_t id, const std::string& text, int hour, int minute,
                        int day_offset, int year, int month, int day,
                        int delay_seconds, int trigger_unix, std::string& out_error);

    // out_error: not-found when the id is unknown or already cancelled.
    bool CancelReminder(uint32_t id, std::string& out_error);
    bool CancelAll(std::string& out_error);

    // Snapshot of non-cancelled reminders, oldest id first. Completed tasks are excluded by
    // default; pass true only when the caller explicitly requests reminder history.
    std::vector<ReminderTask> ListReminders(bool include_completed = false) const;

    // Marks the pending tasks whose trigger time has passed as due, persists the changes and
    // returns how many tasks changed state.
    size_t MarkDueTasks();

    // Copies the lowest-id due task into out. Read-only: only MarkPlaying() moves it to kPlaying,
    // so a failed playback start leaves the task due for the next tick.
    bool TakeNextDueTask(ReminderTask& out);
    // Claims a due play_music task scheduled alongside an awaiting spoken reminder.
    // Relative schedules may differ by a few seconds because the model creates two tool calls.
    bool TakeDueMusicFollowup(ReminderTask& out);

    // kDue -> kPlaying, recording last_fired_unix.
    void MarkPlaying(uint32_t id);

    // Rolls kPlaying back to kDue so the task is retried on a later tick.
    void MarkPlaybackFailed(uint32_t id);

    // A successful utterance starts a response window; it does not complete the reminder.
    void OnPlaybackFinished(uint32_t id, PcmTtsPlayer::Error error);
    // Completes a non-interactive action after the target player has accepted its start request.
    // Recurring tasks advance to their next scheduled occurrence.
    bool CompleteAutomaticAction(uint32_t id, std::string& out_error);
    bool GetAwaitingResponseTask(ReminderTask& out) const;
    // Resolves the specified awaiting/paused reminder. Snooze returns it to due after delay_ms.
    bool ResolveReminderResponse(uint32_t id, bool completed, uint64_t delay_ms,
                                 std::string& out_error);
    // A response-processing timeout after detected user speech increments retry_count; after
    // two retries the task is paused. Silence alone does not trigger a retry.
    bool RetryAwaitingResponse(uint32_t id, uint64_t delay_ms);
    // Defers an awaiting task after an infrastructure/listening failure without consuming a retry.
    bool DeferAwaitingResponse(uint32_t id, uint64_t delay_ms);
    // Pauses an awaiting-response reminder when the server closes the response session.
    bool PauseReminder(uint32_t id);

    // "pending"/"due"/"playing"/"awaiting_response"/"completed"/"cancelled"/"paused".
    static const char* StateName(ReminderState state);
    // "relative"/"absolute"/"daily"/"weekly".
    static const char* TypeName(ReminderType type);
    static const char* ActionName(ReminderAction action);

private:
    static uint64_t NowMonotonicMs();
    static int64_t NowUnixSeconds();
    // The device clock is only trusted past 2025-01-01 UTC, like the rest of the firmware.
    static bool IsSystemTimeSynced();
    static bool IsRecurring(ReminderType type);
    static int64_t ComputeNextDaily(int hour, int minute, int64_t after_unix);
    static int64_t ComputeNextWeekly(int weekday, int hour, int minute, int64_t after_unix);
    static int64_t ComputeNextTrigger(const ReminderTask& task, int64_t after_unix);
    // Validates the schedule for |type| and fills the trigger/rule fields of |task|. Returns an
    // empty string on success, otherwise one of the CreateReminder() error codes.
    static std::string BuildSchedule(ReminderType type, uint64_t delay_ms, int64_t trigger_unix,
                                    int hour, int minute, int day_offset, int year, int month,
                                    int day, int daily_hour, int daily_minute,
                                    int weekly_weekday, int weekly_hour, int weekly_minute,
                                    uint64_t created_ms, ReminderTask& task);

    ReminderTask* FindLocked(uint32_t id);
    const ReminderTask* FindLocked(uint32_t id) const;
    size_t ActiveCountLocked() const;
    // Drops the oldest finished tasks when the stored list is full, keeping the newest id as the
    // monotonic anchor so restored ids never collide.
    void PruneFinishedLocked();
    bool LoadLocked();
    bool SaveLocked();

    mutable std::mutex mutex_;
    std::vector<ReminderTask> tasks_;
    uint32_t next_id_ = 1;
    bool relative_restore_pending_ = false;  // Wait for SNTP before restoring persisted relative deadlines.
};

#endif  // REMINDER_MANAGER_H_
