#ifndef DFPLAYER_CONTROLLER_H_
#define DFPLAYER_CONTROLLER_H_

#include <cstdint>
#include <cstddef>
#include <array>
#include <string>
#include <mutex>
#include <vector>
#include <atomic>
#include <functional>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "dfplayer_track.h"

#include <driver/gpio.h>
#include <driver/uart.h>

class DFPlayerController {
public:
    static DFPlayerController& GetInstance();
    bool Initialize();

    enum class PlaybackEventType : uint8_t { kStarted, kPaused, kCompleted, kStopped };
    struct PlaybackEvent {
        PlaybackEventType type;
        uint8_t folder;
        uint16_t track;
        uint64_t monotonic_ms;
        bool stats_excluded = false;
    };
    using PlaybackObserver = std::function<void(const PlaybackEvent&)>;
    void SetPlaybackObserver(PlaybackObserver observer);
    void SetNextPlaybackStatsExcluded(bool excluded) {
        next_playback_stats_excluded_.store(excluded);
    }

    std::string Play(uint16_t track, uint8_t repeat_count = 1);
    std::string PlayFolder(uint8_t folder, uint8_t track, uint8_t repeat_count = 1);
    std::string PlayFolderSequence(uint8_t folder, const std::vector<uint8_t>& tracks, uint8_t repeat_count = 1);
    std::string PlaySequence(const std::vector<DFPlayerTrackRef>& tracks, uint8_t repeat_count = 1);
    std::string QueryFolderCount();
    std::string QueryFolderTrackCount(uint8_t folder);
    std::string TogglePlayPause();
    std::string Pause();
    std::string PauseIfPlaying();
    std::string Resume();
    std::string Stop();
    std::string Next();
    std::string Previous();
    std::string SetVolume(int volume);
    std::string Sleep();
    std::string Wake();
    std::string Status();

private:
    DFPlayerController() = default;
    static constexpr std::size_t kMaxSequenceTracks = 2048;

    bool SendCommandLocked(uint8_t command, uint16_t parameter, bool feedback = false);
    bool QueryLocked(uint8_t command, uint16_t& value, uint16_t parameter = 0, bool* folder_not_found = nullptr);
    static void UartRxTask(void* context);
    void UartRxLoop();
    void DrainPlaybackEventsLocked();
    void ClearFolderSequenceEventsLocked();
    void FailFolderSequenceLocked(const char* reason);
    const char* FolderSequenceStateNameLocked() const;
    int CheckCardLocked();
    std::string ResultLocked(const char* status, bool confirmed, const char* message,
                             const char* code = nullptr) const;
    bool ReadyLocked() const;
    static void PlaybackMonitorTask(void* context);
    void MonitorPlayback();
    bool RecoverModuleLocked();
    void StartPlaybackTrackingLocked(uint8_t repeat_count);
    void FreezePlaybackTimerLocked(int64_t now_ms);
    void NotifyPlaybackObserverLocked(PlaybackEventType type, int64_t now_ms);
    bool ReplayCurrentTrackLocked();
    bool PrepareControlAfterPlaybackEndLocked();
    bool EnsureFolderTrackCountLocked(uint8_t folder, uint16_t& count,
                                      bool& playing, bool& folder_not_found);
    void ResetPlaybackSessionLocked();
    std::string PlaySequenceInternal(const std::vector<DFPlayerTrackRef>& tracks, uint8_t repeat_count, const char* command_name);
    bool SendFolderSequenceTrackAttemptLocked();
    void CompleteFolderSequenceTrackLocked(const char* reason, bool skipped = false);

    std::timed_mutex mutex_;
    bool initialized_ = false;
    bool sleeping_ = false;
    bool tf_card_present_ = false;
    bool busy_pin_configured_ = false;
    int volume_ = 15;
    enum class FolderSequenceState : uint8_t { kIdle, kStarting, kActive, kRecovering, kFault, kCompleted };
    FolderSequenceState folder_sequence_state_ = FolderSequenceState::kIdle;
    bool sequence_fault_ = false;
    bool playback_confirmed_ = false;
    bool player_state_valid_ = false;
    bool monitor_paused_ = false;
    bool last_control_paused_ = false;
    bool last_control_stopped_ = false;
    bool target_track_valid_ = false;
    int64_t query_quarantine_until_us_ = 0;
    uint32_t last_seen_invalid_frames_ = 0;
    uint32_t last_seen_event_queue_drops_ = 0;
    uint32_t last_seen_response_queue_drops_ = 0;
    int last_device_count_ = -1;
    std::string last_command_ = "none";
    std::string last_status_ = "not_initialized";
    bool last_confirmed_ = false;
    int current_track_ = 0;
    int current_folder_ = -1;  // -1=unknown after boot, 0=root directory, 1-99=numbered TF-card folder
    int player_reported_state_ = -1;  // Last valid 0x42 report; not proof of audible playback
    struct UartResponse { std::array<uint8_t, 10> frame{}; int64_t received_at_us = 0; };
    QueueHandle_t playback_event_queue_ = nullptr;
    QueueHandle_t uart_response_queue_ = nullptr;
    TaskHandle_t uart_rx_task_ = nullptr;
    std::atomic<uint32_t> rx_valid_frames_{0};
    std::atomic<uint32_t> rx_invalid_frames_{0};
    std::atomic<uint32_t> rx_event_frames_{0};
    std::atomic<uint32_t> rx_event_queue_drops_{0};
    std::atomic<uint32_t> rx_response_queue_drops_{0};
    TaskHandle_t playback_monitor_task_ = nullptr;
    bool playback_monitor_active_ = false;
    PlaybackObserver playback_observer_;
    std::atomic<bool> next_playback_stats_excluded_{false};
    bool current_playback_stats_excluded_ = false;
    bool stats_completion_event_consumed_ = false;
    uint8_t repeat_count_ = 1;
    uint8_t completed_play_count_ = 0;
    int64_t playback_elapsed_ms_ = 0;
    int64_t playback_segment_start_ms_ = 0;
    bool playback_segment_active_ = false;
    bool playback_seen_playing_ = false;
    bool folder_sequence_active_ = false;
    uint16_t folder_sequence_track_count_ = 0;
    uint32_t folder_sequence_completed_ = 0;
    uint32_t folder_sequence_skipped_ = 0;
    uint8_t folder_sequence_repeat_count_ = 1;
    uint8_t folder_sequence_completed_rounds_ = 0;
    std::array<DFPlayerTrackRef, kMaxSequenceTracks> folder_sequence_tracks_{};
    uint16_t folder_sequence_index_ = 0;
    uint8_t folder_sequence_attempts_ = 0;
    int64_t folder_sequence_start_deadline_ms_ = 0;
    uint8_t folder_stopped_confirmations_ = 0;
    uint8_t consecutive_status_query_failures_ = 0;
    uint8_t busy_state_mismatch_samples_ = 0;
    bool busy_mismatch_recovery_attempted_ = false;
    bool playback_finished_event_pending_ = false;
    uint16_t playback_finished_event_track_ = 0;
    // Zero means unknown; cache only confirmed non-empty folder counts.
    std::array<uint16_t, 100> folder_track_cache_{};
};

#endif
