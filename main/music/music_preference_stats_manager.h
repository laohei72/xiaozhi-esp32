#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

class MusicPreferenceStatsManager {
public:
    enum class LocalEvent : uint8_t { kStarted, kPaused, kCompleted, kStopped };
    enum class NetworkResult : uint8_t { kPaused, kCompleted, kStopped, kFailed };

    MusicPreferenceStatsManager() = default;
    MusicPreferenceStatsManager(const MusicPreferenceStatsManager&) = delete;
    MusicPreferenceStatsManager& operator=(const MusicPreferenceStatsManager&) = delete;

    // Starts a private worker. Failure disables statistics only.
    bool Init();

    // These methods only enqueue fixed-size events; they never perform file I/O.
    void OnNetworkStarted(uint32_t session_id, const std::string& title,
                          uint32_t track_duration_ms, bool continuation,
                          int64_t unix_time, uint64_t monotonic_ms,
                          bool excluded_from_stats = false);
    void OnNetworkFinished(uint32_t session_id, NetworkResult result,
                           int64_t unix_time, uint64_t monotonic_ms);
    void OnLocalPlaybackEvent(LocalEvent event, uint8_t folder, uint16_t track,
                              uint64_t monotonic_ms);

    bool GetStats(const std::string& view, const std::string& period, int limit,
                  std::string& result, std::string& error) const;
    bool IsReady() const { return ready_.load(); }

private:
    enum class EventType : uint8_t {
        kNetworkStarted, kNetworkPaused, kNetworkCompleted, kNetworkStopped,
        kNetworkFailed, kLocalStarted, kLocalPaused, kLocalCompleted, kLocalStopped
    };

    struct Event {
        EventType type = EventType::kNetworkStarted;
        uint32_t session_id = 0;
        uint32_t track_duration_ms = 0;
        bool continuation = false;
        bool excluded_from_stats = false;
        uint8_t folder = 0;
        uint16_t track = 0;
        int64_t unix_time = 0;
        uint64_t monotonic_ms = 0;
        char title[257] = {};
    };

    struct SongStat {
        std::string title;
        uint64_t total_plays = 0;
        int64_t last_played_at = 0;
    };

    struct RecentPlay {
        uint16_t song_index = 0;
        int64_t played_at = 0;
        uint32_t duration_ms = 0;
        uint8_t source = 0;  // 0=network, 1=TF card
    };

    struct ActivePlayback {
        bool active = false;
        bool paused = false;
        bool excluded_from_stats = false;
        uint32_t session_id = 0;
        uint8_t folder = 0;
        uint16_t track = 0;
        std::string title;
        uint32_t track_duration_ms = 0;
        int64_t started_at = 0;
        uint64_t elapsed_ms = 0;
        uint64_t segment_started_ms = 0;
    };

    static void WorkerEntry(void* context);
    void WorkerLoop();
    bool Enqueue(const Event& event);
    bool Load();
    bool SaveSnapshot();
    bool ProcessEvent(const Event& event);
    bool ProcessNetworkEvent(const Event& event);
    bool ProcessLocalEvent(const Event& event, const std::string& title);
    bool RecordPlayLocked(const ActivePlayback& playback, uint8_t source);
    static uint64_t ElapsedMs(const ActivePlayback& playback, uint64_t now_ms);
    static int64_t TrustedUnixNow();

    QueueHandle_t queue_ = nullptr;
    TaskHandle_t task_ = nullptr;
    std::atomic<bool> ready_{false};
    std::atomic<bool> accepting_events_{false};
    std::atomic<uint32_t> dropped_events_{0};
    mutable std::mutex mutex_;
    std::vector<SongStat> songs_;
    std::vector<RecentPlay> recent_;
    ActivePlayback network_active_;
    ActivePlayback local_active_;
};
