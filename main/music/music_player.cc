#include "music_player.h"

#include <memory>
#include <new>
#include <cstdio>
#include <cstring>
#include <strings.h>
#include <utility>

#include "audio_codec.h"
#include "board.h"

#include <esp_http_client.h>
#include <esp_log.h>

namespace {
constexpr char TAG[] = "MusicPlayer";
constexpr uint32_t kMusicTaskStackSize = 6144;
constexpr UBaseType_t kMusicTaskPriority = 2;
constexpr uint32_t kHttpTimeoutMs = 5000;
constexpr size_t kHttpReadChunkBytes = 4096;
constexpr size_t kContentRangeBufferSize = 128;

struct HttpResponseHeaders {
    char content_range[kContentRangeBufferSize] = {};
};

esp_err_t OnHttpEvent(esp_http_client_event_t* event) {
    if (event == nullptr || event->user_data == nullptr) {
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key != nullptr &&
        event->header_value != nullptr &&
        strcasecmp(event->header_key, "Content-Range") == 0) {
        auto* headers = static_cast<HttpResponseHeaders*>(event->user_data);
        std::snprintf(headers->content_range, sizeof(headers->content_range), "%s",
                      event->header_value);
    }
    return ESP_OK;
}

bool ParseContentRange(const char* value, uint64_t& start, uint64_t& end, uint64_t& total) {
    if (value == nullptr || value[0] == '\0') {
        return false;
    }
    unsigned long long parsed_start = 0;
    unsigned long long parsed_end = 0;
    unsigned long long parsed_total = 0;
    char trailing = '\0';
    if (std::sscanf(value, "bytes %llu-%llu/%llu%c", &parsed_start, &parsed_end,
                    &parsed_total, &trailing) != 3) {
        return false;
    }
    if (parsed_end < parsed_start || parsed_total == 0 || parsed_end >= parsed_total) {
        return false;
    }
    start = static_cast<uint64_t>(parsed_start);
    end = static_cast<uint64_t>(parsed_end);
    total = static_cast<uint64_t>(parsed_total);
    return true;
}

std::string BuildAudioUrl(const std::string& base_url, const std::string& audio_url) {
    if (audio_url.rfind("http://", 0) == 0 || audio_url.rfind("https://", 0) == 0) {
        return audio_url;
    }
    if (base_url.empty() || audio_url.empty()) {
        return {};
    }
    const bool base_has_slash = base_url.back() == '/';
    const bool path_has_slash = audio_url.front() == '/';
    if (base_has_slash && path_has_slash) {
        return base_url + audio_url.substr(1);
    }
    if (!base_has_slash && !path_has_slash) {
        return base_url + "/" + audio_url;
    }
    return base_url + audio_url;
}

bool IsBusyState(MusicPlayer::State state) {
    return state == MusicPlayer::State::kOpening ||
           state == MusicPlayer::State::kPlaying ||
           state == MusicPlayer::State::kPauseRequested ||
           state == MusicPlayer::State::kDraining ||
           state == MusicPlayer::State::kStopRequested;
}
}  // namespace

MusicPlayer::MusicPlayer(AudioService& audio_service) : audio_service_(audio_service) {}

MusicPlayer::~MusicPlayer() {
    // Application is a process-lifetime singleton. Stop is still requested for orderly teardown;
    // the worker owns and releases its HTTP client on its own task.
    Stop();
}

bool MusicPlayer::Play(const std::string& server_base_url, const Track& track,
                       FinishedCallback finished_callback, StartedCallback started_callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (IsBusyState(state_) || server_base_url.empty() || track.id.empty() ||
        track.audio_url.empty() || track.size_bytes == 0 || (track.size_bytes & 1U) != 0) {
        ESP_LOGW(TAG, "Play rejected: busy or invalid server/track metadata");
        return false;
    }

    server_base_url_ = server_base_url;
    current_track_ = track;
    resume_offset_bytes_ = 0;
    pause_requested_.store(false);
    stop_requested_.store(false);
    session_id_ = ++next_session_id_;
    if (session_id_ == 0) {
        session_id_ = ++next_session_id_;
    }
    state_ = State::kOpening;
    finished_callback_ = std::move(finished_callback);
    started_callback_ = std::move(started_callback);
    if (!StartWorkerLocked()) {
        state_ = State::kError;
        finished_callback_ = nullptr;
        started_callback_ = nullptr;
        return false;
    }
    return true;
}

bool MusicPlayer::Pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ == State::kPaused) {
        return true;
    }
    if (!IsBusyState(state_) || state_ == State::kStopRequested) {
        return false;
    }
    pause_requested_.store(true);
    state_ = State::kPauseRequested;
    return true;
}

bool MusicPlayer::Resume(FinishedCallback finished_callback, StartedCallback started_callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != State::kPaused || current_track_.id.empty() ||
        resume_offset_bytes_ >= current_track_.size_bytes) {
        return false;
    }

    pause_requested_.store(false);
    stop_requested_.store(false);
    session_id_ = ++next_session_id_;
    if (session_id_ == 0) {
        session_id_ = ++next_session_id_;
    }
    state_ = State::kOpening;
    finished_callback_ = std::move(finished_callback);
    started_callback_ = std::move(started_callback);
    if (!StartWorkerLocked()) {
        state_ = State::kError;
        finished_callback_ = nullptr;
        started_callback_ = nullptr;
        return false;
    }
    return true;
}

bool MusicPlayer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (IsBusyState(state_)) {
        stop_requested_.store(true);
        pause_requested_.store(false);
        state_ = State::kStopRequested;
        return true;
    }
    if (state_ == State::kPaused || state_ == State::kCompleted ||
        state_ == State::kError || state_ == State::kIdle) {
        state_ = State::kStopped;
        resume_offset_bytes_ = 0;
        return true;
    }
    return false;
}

bool MusicPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return IsBusyState(state_);
}

MusicPlayer::State MusicPlayer::GetState() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

uint64_t MusicPlayer::GetResumeOffsetBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return resume_offset_bytes_;
}

MusicPlayer::Track MusicPlayer::GetCurrentTrack() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_track_;
}

bool MusicPlayer::StartWorkerLocked() {
    if (xTaskCreate(WorkerEntry, "music_pcm", kMusicTaskStackSize, this,
                    kMusicTaskPriority, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create music worker task");
        return false;
    }
    return true;
}

bool MusicPlayer::IsCurrentSession(uint32_t session_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_id != 0 && session_id == session_id_;
}

void MusicPlayer::WorkerEntry(void* arg) {
    auto* player = static_cast<MusicPlayer*>(arg);
    uint32_t session_id = 0;
    {
        std::lock_guard<std::mutex> lock(player->mutex_);
        session_id = player->session_id_;
    }
    player->WorkerTask(session_id);
    vTaskDelete(nullptr);
}

void MusicPlayer::WorkerTask(uint32_t session_id) {
    std::string base_url;
    Track track;
    uint64_t start_offset = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_id != session_id_) {
            return;
        }
        base_url = server_base_url_;
        track = current_track_;
        start_offset = resume_offset_bytes_;
    }

    Result result = Result::kHttpError;
    uint64_t confirmed_offset = start_offset;
    bool update_offset = false;
    bool pcm_started = false;
    bool reached_eof = false;
    uint64_t body_bytes_read = 0;
    uint64_t pcm_bytes_submitted = 0;
    bool has_pending_byte = false;
    uint8_t pending_byte = 0;

    const std::string url = BuildAudioUrl(base_url, track.audio_url);
    HttpResponseHeaders response_headers;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = static_cast<int>(kHttpReadChunkBytes);
    config.event_handler = OnHttpEvent;
    config.user_data = &response_headers;

    esp_http_client_handle_t client = url.empty() ? nullptr : esp_http_client_init(&config);
    if (client == nullptr) {
        FinishSession(session_id, Result::kHttpError, confirmed_offset, false);
        return;
    }

    if (start_offset > 0) {
        char range[48];
        std::snprintf(range, sizeof(range), "bytes=%llu-",
                      static_cast<unsigned long long>(start_offset));
        if (esp_http_client_set_header(client, "Range", range) != ESP_OK) {
            esp_http_client_cleanup(client);
            FinishSession(session_id, Result::kHttpError, confirmed_offset, false);
            return;
        }
    }

    if (esp_http_client_open(client, 0) != ESP_OK) {
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kHttpError, confirmed_offset, false);
        return;
    }

    const int64_t content_length = esp_http_client_fetch_headers(client);
    const int status_code = esp_http_client_get_status_code(client);
    bool response_valid = content_length > 0;
    uint64_t range_start = 0;
    uint64_t range_end = 0;
    uint64_t range_total = 0;

    if (start_offset == 0 && status_code == 200) {
        response_valid = response_valid &&
                         static_cast<uint64_t>(content_length) == track.size_bytes;
    } else {
        response_valid = response_valid && status_code == 206 &&
                         ParseContentRange(response_headers.content_range, range_start,
                                           range_end, range_total) &&
                         range_start == start_offset && range_total == track.size_bytes &&
                         range_end >= range_start && range_end + 1 == track.size_bytes &&
                         static_cast<uint64_t>(content_length) == range_end - range_start + 1;
    }

    if (!response_valid || (start_offset & 1U) != 0 ||
        start_offset >= track.size_bytes ||
        static_cast<uint64_t>(content_length) > track.size_bytes - start_offset) {
        ESP_LOGE(TAG, "Invalid HTTP response for %s: status=%d length=%lld offset=%llu",
                 track.id.c_str(), status_code, static_cast<long long>(content_length),
                 static_cast<unsigned long long>(start_offset));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kInvalidResponse, confirmed_offset, false);
        return;
    }

    if (pause_requested_.load() || stop_requested_.load()) {
        result = stop_requested_.load() ? Result::kStopped : Result::kPaused;
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, result, confirmed_offset, false);
        return;
    }

    // Keep the worker task stack small: the HTTP and PCM staging buffers are large
    // enough to live on the heap rather than as local arrays in this task.
    std::unique_ptr<uint8_t[]> io_buffer(
        new (std::nothrow) uint8_t[kHttpReadChunkBytes * 2 + 1]);
    if (!io_buffer) {
        ESP_LOGE(TAG, "Audio error: PCM staging buffer allocation failed");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kAudioError, confirmed_offset, false);
        return;
    }
    char* read_buffer = reinterpret_cast<char*>(io_buffer.get());
    uint8_t* pcm_buffer = io_buffer.get() + kHttpReadChunkBytes;

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        ESP_LOGE(TAG, "Audio error: board audio codec is null");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kAudioError, confirmed_offset, false);
        return;
    }
    if (codec->output_sample_rate() != kSampleRate || codec->output_channels() != kChannels) {
        ESP_LOGE(TAG, "Audio error: output format mismatch, got %d Hz / %d channels, need %d Hz / %d channel",
                 codec->output_sample_rate(), codec->output_channels(), kSampleRate, kChannels);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kAudioError, confirmed_offset, false);
        return;
    }
    if (!audio_service_.BeginPcmPlayback(kSampleRate, kChannels, session_id)) {
        ESP_LOGE(TAG, "Audio error: BeginPcmPlayback rejected session %lu",
                 static_cast<unsigned long>(session_id));
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        FinishSession(session_id, Result::kAudioError, confirmed_offset, false);
        return;
    }
    pcm_started = true;
    StartedCallback started_callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_id == session_id_) {
            state_ = State::kPlaying;
            started_callback = started_callback_;
            started_callback_ = nullptr;
        }
    }
    if (started_callback) started_callback(session_id, track);
    ESP_LOGI(TAG, "Playing %s from PCM byte %llu", track.title.c_str(),
             static_cast<unsigned long long>(start_offset));

    while (true) {
        if (stop_requested_.load() || pause_requested_.load()) {
            break;
        }

        const int bytes_read =
            esp_http_client_read(client, read_buffer, static_cast<int>(kHttpReadChunkBytes));
        if (bytes_read < 0) {
            if (stop_requested_.load() || pause_requested_.load()) {
                break;
            }
            result = Result::kHttpError;
            break;
        }
        if (bytes_read == 0) {
            reached_eof = true;
            if (body_bytes_read == static_cast<uint64_t>(content_length) &&
                !has_pending_byte) {
                result = Result::kCompleted;
            } else {
                result = Result::kHttpError;
            }
            break;
        }

        const size_t prefix = has_pending_byte ? 1 : 0;
        if (has_pending_byte) {
            pcm_buffer[0] = pending_byte;
        }
        std::memcpy(pcm_buffer + prefix, read_buffer,
                    static_cast<size_t>(bytes_read));
        const size_t combined_size = prefix + static_cast<size_t>(bytes_read);
        const size_t even_size = combined_size & ~static_cast<size_t>(1);

        if (even_size > 0) {
            if (!audio_service_.WritePcmData(pcm_buffer, even_size, false)) {
                ESP_LOGE(TAG, "Audio error: WritePcmData failed, session=%lu offset=%llu body_read=%llu submitted=%llu chunk=%u",
                         static_cast<unsigned long>(session_id),
                         static_cast<unsigned long long>(start_offset),
                         static_cast<unsigned long long>(body_bytes_read),
                         static_cast<unsigned long long>(pcm_bytes_submitted),
                         static_cast<unsigned>(even_size));
                result = Result::kAudioError;
                break;
            }
            pcm_bytes_submitted += even_size;
        }

        has_pending_byte = even_size != combined_size;
        if (has_pending_byte) {
            pending_byte = pcm_buffer[even_size];
        }
        body_bytes_read += static_cast<uint64_t>(bytes_read);
    }

    if (stop_requested_.load()) {
        result = Result::kStopped;
    } else if (pause_requested_.load()) {
        result = Result::kPaused;
    } else if (!reached_eof && result == Result::kCompleted) {
        result = Result::kHttpError;
    }

    if (pcm_started) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (session_id == session_id_) {
                state_ = State::kDraining;
            }
        }
        const bool drained = audio_service_.EndPcmPlayback();
        if (!drained) {
            ESP_LOGE(TAG, "Audio error: EndPcmPlayback failed, session=%lu result_before_drain=%s offset=%llu body_read=%llu submitted=%llu eof=%d",
                     static_cast<unsigned long>(session_id), GetResultName(result),
                     static_cast<unsigned long long>(start_offset),
                     static_cast<unsigned long long>(body_bytes_read),
                     static_cast<unsigned long long>(pcm_bytes_submitted), reached_eof ? 1 : 0);
            result = Result::kAudioError;
            update_offset = false;
        } else {
            // EndPcmPlayback() returning true means every submitted PCM frame has left the
            // shared output queue. A trailing unpaired byte was never submitted, so resume
            // from the last even byte and request that byte again with HTTP Range.
            confirmed_offset = start_offset + pcm_bytes_submitted;
            update_offset = true;
            if (result == Result::kCompleted) {
                confirmed_offset = track.size_bytes;
            }
            // Stop/Pause can arrive while EndPcmPlayback() is draining the final queued frames.
            // Re-read the flags after the drain so a late user command is not lost.
            if (stop_requested_.load()) {
                result = Result::kStopped;
            } else if (pause_requested_.load() && result != Result::kCompleted) {
                result = Result::kPaused;
            }
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    FinishSession(session_id, result, confirmed_offset, update_offset);
}

void MusicPlayer::FinishSession(uint32_t session_id, Result result, uint64_t confirmed_offset,
                                 bool update_offset) {
    FinishedCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (session_id == 0 || session_id != session_id_) {
            ESP_LOGW(TAG, "Ignoring stale music session %lu",
                     static_cast<unsigned long>(session_id));
            return;
        }
        if (update_offset) {
            resume_offset_bytes_ = confirmed_offset;
        }
        switch (result) {
            case Result::kCompleted:
                state_ = State::kCompleted;
                resume_offset_bytes_ = current_track_.size_bytes;
                break;
            case Result::kPaused:
                state_ = State::kPaused;
                break;
            case Result::kStopped:
                state_ = State::kStopped;
                resume_offset_bytes_ = 0;
                break;
            case Result::kHttpError:
            case Result::kInvalidResponse:
            case Result::kAudioError:
            case Result::kTaskCreateFailed:
                state_ = State::kError;
                break;
        }
        callback = std::move(finished_callback_);
        finished_callback_ = nullptr;
        started_callback_ = nullptr;
    }
    ESP_LOGI(TAG, "Music session %lu finished: %s",
             static_cast<unsigned long>(session_id), GetResultName(result));
    if (callback) {
        // Worker-task context: callers must schedule Application/UI changes onto the main task.
        callback(session_id, result);
    }
}

const char* MusicPlayer::GetStateName(State state) {
    switch (state) {
        case State::kIdle: return "idle";
        case State::kOpening: return "opening";
        case State::kPlaying: return "playing";
        case State::kPauseRequested: return "pause-requested";
        case State::kDraining: return "draining";
        case State::kPaused: return "paused";
        case State::kStopRequested: return "stop-requested";
        case State::kStopped: return "stopped";
        case State::kCompleted: return "completed";
        case State::kError: return "error";
    }
    return "unknown";
}

const char* MusicPlayer::GetResultName(Result result) {
    switch (result) {
        case Result::kCompleted: return "completed";
        case Result::kPaused: return "paused";
        case Result::kStopped: return "stopped";
        case Result::kHttpError: return "http-error";
        case Result::kInvalidResponse: return "invalid-response";
        case Result::kAudioError: return "audio-error";
        case Result::kTaskCreateFailed: return "task-create-failed";
    }
    return "unknown";
}
