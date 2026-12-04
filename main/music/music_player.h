#ifndef MUSIC_PLAYER_H_
#define MUSIC_PLAYER_H_

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

#include "audio_service.h"

/**
 * Streams server-preconverted 24 kHz mono s16le PCM into AudioService.
 *
 * The HTTP client and every operation on it belong exclusively to the worker task.
 * Pause is drain-based: the worker stops reading, ends the PCM session, waits until the
 * shared playback queue has drained, then commits the byte offset that Resume() will use
 * in the next HTTP Range request.
 *
 * Application is responsible for audio-source arbitration. This class never changes
 * DeviceState and must not run concurrently with PcmTtsPlayer or server Opus playback.
 */
class MusicPlayer {
public:
    static constexpr int kSampleRate = 24000;
    static constexpr int kChannels = 1;

    struct Track {
        std::string id;
        std::string title;
        std::string audio_url;  // absolute URL or path relative to server_base_url
        uint64_t size_bytes = 0;
        uint32_t duration_ms = 0;
    };

    enum class State {
        kIdle,
        kOpening,
        kPlaying,
        kPauseRequested,
        kDraining,
        kPaused,
        kStopRequested,
        kStopped,
        kCompleted,
        kError,
    };

    enum class Result {
        kCompleted,
        kPaused,
        kStopped,
        kHttpError,
        kInvalidResponse,
        kAudioError,
        kTaskCreateFailed,
    };

    using StartedCallback = std::function<void(uint32_t session_id, const Track& track)>;
    using FinishedCallback = std::function<void(uint32_t session_id, Result result)>;

    explicit MusicPlayer(AudioService& audio_service);
    ~MusicPlayer();

    MusicPlayer(const MusicPlayer&) = delete;
    MusicPlayer& operator=(const MusicPlayer&) = delete;

    // Starts a new track from byte offset zero. The server base URL must include scheme,
    // host and optional port, for example "http://192.168.3.50:8765".
    bool Play(const std::string& server_base_url, const Track& track,
              FinishedCallback finished_callback, StartedCallback started_callback = nullptr);

    // Requests a graceful pause. The callback fires only after the PCM output queue drains.
    bool Pause();

    // Resumes a previously paused track using HTTP Range at the last confirmed byte offset.
    bool Resume(FinishedCallback finished_callback, StartedCallback started_callback = nullptr);

    // Stops the current track. Already queued PCM is drained before the stop is reported.
    bool Stop();

    bool IsBusy() const;
    State GetState() const;
    uint64_t GetResumeOffsetBytes() const;
    Track GetCurrentTrack() const;

    static const char* GetStateName(State state);
    static const char* GetResultName(Result result);

private:
    AudioService& audio_service_;
    mutable std::mutex mutex_;
    std::atomic<bool> pause_requested_{false};
    std::atomic<bool> stop_requested_{false};

    State state_ = State::kIdle;
    uint32_t session_id_ = 0;
    uint32_t next_session_id_ = 0;
    std::string server_base_url_;
    Track current_track_;
    uint64_t resume_offset_bytes_ = 0;
    FinishedCallback finished_callback_;
    StartedCallback started_callback_;

    static void WorkerEntry(void* arg);
    void WorkerTask(uint32_t session_id);
    bool StartWorkerLocked();
    bool IsCurrentSession(uint32_t session_id) const;
    void FinishSession(uint32_t session_id, Result result, uint64_t confirmed_offset,
                       bool update_offset);
};

#endif  // MUSIC_PLAYER_H_
