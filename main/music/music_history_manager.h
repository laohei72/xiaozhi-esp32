#ifndef MUSIC_HISTORY_MANAGER_H_
#define MUSIC_HISTORY_MANAGER_H_

#include <cstdint>
#include <string>
#include <vector>

#include "music_player.h"

class MusicHistoryManager {
public:
    enum class PauseReason { kNone, kReminder, kConversation, kUser };
    static constexpr size_t kMaxRecords = 100;

    struct Record {
        uint32_t id = 0;
        std::string song_id;
        std::string title;
        int64_t started_at = 0;
        int64_t ended_at = 0;
        uint64_t duration_ms = 0;
        uint32_t reminder_interruptions = 0;
        uint32_t conversation_interruptions = 0;
        uint32_t user_pauses = 0;
        std::string result = "active";
        bool active = false;
        bool segment_active = false;
        uint64_t segment_started_monotonic_ms = 0;
        int64_t segment_started_unix = 0;
        uint32_t track_duration_ms = 0;
    };

    MusicHistoryManager() = default;
    MusicHistoryManager(const MusicHistoryManager&) = delete;
    MusicHistoryManager& operator=(const MusicHistoryManager&) = delete;

    // Must run after ReminderManager::Init() has mounted the shared LittleFS partition.
    void Init();

    // Called after PCM playback has actually started, on the Application main task.
    // A resumed track reopens its existing logical record rather than adding a new one.
    void OnPlaybackStarted(const MusicPlayer::Track& track, int64_t now_unix,
                           uint64_t now_monotonic_ms);

    // kPaused closes only the current audible segment. Terminal results close the record.
    void OnPlaybackFinished(const MusicPlayer::Track& track, MusicPlayer::Result result,
                            int64_t now_unix, uint64_t now_monotonic_ms,
                            PauseReason pause_reason = PauseReason::kNone);

    // Used when a track is stopped/replaced while already paused and no worker callback remains.
    void FinalizeActive(const char* result, int64_t now_unix, uint64_t now_monotonic_ms);

    std::vector<Record> GetLatest(size_t limit) const;
    size_t Size() const { return records_.size(); }
    bool IsReady() const { return storage_ready_; }

private:
    bool Load();
    bool Save() const;
    void CloseSegment(Record& record, int64_t now_unix, uint64_t now_monotonic_ms);
    void Finalize(Record& record, const char* result, int64_t now_unix,
                  uint64_t now_monotonic_ms);
    void Prune();

    std::vector<Record> records_;  // Oldest first; active record, if any, is the newest.
    uint32_t next_id_ = 1;
    bool storage_ready_ = false;
};

#endif  // MUSIC_HISTORY_MANAGER_H_
