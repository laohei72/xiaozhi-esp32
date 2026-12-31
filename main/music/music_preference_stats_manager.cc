#include "music_preference_stats_manager.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <limits>
#include <iterator>
#include <utility>

#include <cJSON.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <unistd.h>

#include "cjson_utils.h"
#include "music_index_manager.h"
#include "reminder_storage.h"

namespace {
constexpr char kTag[] = "MusicPrefStats";
constexpr char kDataPath[] = "/reminders/music_preference_stats.json";
constexpr char kTempPath[] = "/reminders/music_preference_stats.tmp";
constexpr size_t kMaxFileBytes = 256 * 1024;
constexpr size_t kMaxSongs = 512;
constexpr size_t kMaxRecent = 1024;
constexpr int64_t kMinTrustedUnix = 1735689600;
constexpr int64_t kThirtyDaysSeconds = 30 * 24 * 60 * 60;
constexpr uint64_t kValidPlaybackMs = 30 * 1000;
constexpr UBaseType_t kQueueDepth = 4;

bool ReadFile(const char* path, std::string& data, bool& not_found) {
    not_found = false;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        not_found = errno == ENOENT;
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return false;
    }
    const long length = std::ftell(file);
    if (length <= 0 || static_cast<size_t>(length) > kMaxFileBytes ||
        std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }
    std::string candidate(static_cast<size_t>(length), '\0');
    const size_t count = std::fread(candidate.data(), 1, candidate.size(), file);
    const bool failed = count != candidate.size() || std::ferror(file);
    const int close_result = std::fclose(file);
    if (failed || close_result != 0) return false;
    data.swap(candidate);
    return true;
}

bool WriteAtomically(const std::string& data) {
    if (data.empty() || data.size() > kMaxFileBytes) return false;
    FILE* file = std::fopen(kTempPath, "wb");
    if (file == nullptr) return false;
    const size_t written = std::fwrite(data.data(), 1, data.size(), file);
    bool ok = written == data.size() && std::fflush(file) == 0;
    if (ok && fsync(fileno(file)) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    if (!ok) {
        std::remove(kTempPath);
        return false;
    }
    std::string verified;
    bool missing = false;
    if (!ReadFile(kTempPath, verified, missing) || verified != data) {
        std::remove(kTempPath);
        return false;
    }
    if (std::rename(kTempPath, kDataPath) != 0) {
        std::remove(kTempPath);
        return false;
    }
    return true;
}

int64_t JsonInt64(const cJSON* object, const char* key, int64_t fallback) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
        item->valuedouble > 9007199254740991.0) return fallback;
    return static_cast<int64_t>(item->valuedouble);
}

uint64_t JsonUint64(const cJSON* object, const char* key, uint64_t fallback) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
        item->valuedouble > 9007199254740991.0) return fallback;
    return static_cast<uint64_t>(item->valuedouble);
}
}  // namespace

int64_t MusicPreferenceStatsManager::TrustedUnixNow() {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    return now > kMinTrustedUnix ? now : 0;
}

bool MusicPreferenceStatsManager::Init() {
    if (ready_.load() || task_ != nullptr) return true;
    if (!ReminderStorage::IsReady()) {
        ESP_LOGW(kTag, "LittleFS is unavailable; preference statistics disabled");
        return false;
    }

    queue_ = xQueueCreate(kQueueDepth, sizeof(Event));
    if (queue_ == nullptr) {
        ESP_LOGW(kTag, "Statistics queue allocation failed; playback remains unaffected");
        return false;
    }
    if (xTaskCreate(&MusicPreferenceStatsManager::WorkerEntry, "music_pref_stats",
                    3072, this, 2, &task_) != pdPASS) {
        task_ = nullptr;
        vQueueDelete(queue_);
        queue_ = nullptr;
        ESP_LOGW(kTag, "Statistics worker creation failed; playback remains unaffected");
        return false;
    }
    accepting_events_.store(true);
    ESP_LOGI(kTag, "Independent preference statistics worker starting");
    return true;
}

bool MusicPreferenceStatsManager::Enqueue(const Event& event) {
    if (!accepting_events_.load() || queue_ == nullptr) return false;
    if (xQueueSend(queue_, &event, 0) == pdTRUE) return true;
    const uint32_t dropped = dropped_events_.fetch_add(1) + 1;
    if (dropped == 1 || dropped % 32 == 0) {
        ESP_LOGW(kTag, "Statistics event queue full; dropped=%u", static_cast<unsigned>(dropped));
    }
    return false;
}

void MusicPreferenceStatsManager::OnNetworkStarted(uint32_t session_id,
                                                    const std::string& title,
                                                    uint32_t track_duration_ms,
                                                    bool continuation,
                                                    int64_t unix_time,
                                                    uint64_t monotonic_ms,
                                                    bool excluded_from_stats) {
    if (title.empty() || title.size() >= sizeof(Event{}.title)) return;
    Event event;
    event.type = EventType::kNetworkStarted;
    event.session_id = session_id;
    event.track_duration_ms = track_duration_ms;
    event.continuation = continuation;
    event.excluded_from_stats = excluded_from_stats;
    event.unix_time = unix_time;
    event.monotonic_ms = monotonic_ms;
    std::memcpy(event.title, title.c_str(), title.size() + 1);
    Enqueue(event);
}

void MusicPreferenceStatsManager::OnNetworkFinished(uint32_t session_id,
                                                     NetworkResult result,
                                                     int64_t unix_time,
                                                     uint64_t monotonic_ms) {
    Event event;
    event.session_id = session_id;
    event.unix_time = unix_time;
    event.monotonic_ms = monotonic_ms;
    switch (result) {
        case NetworkResult::kPaused: event.type = EventType::kNetworkPaused; break;
        case NetworkResult::kCompleted: event.type = EventType::kNetworkCompleted; break;
        case NetworkResult::kStopped: event.type = EventType::kNetworkStopped; break;
        case NetworkResult::kFailed: event.type = EventType::kNetworkFailed; break;
    }
    Enqueue(event);
}

void MusicPreferenceStatsManager::OnLocalPlaybackEvent(LocalEvent local_event,
                                                        uint8_t folder, uint16_t track,
                                                        uint64_t monotonic_ms) {
    Event event;
    event.folder = folder;
    event.track = track;
    event.monotonic_ms = monotonic_ms;
    event.unix_time = TrustedUnixNow();
    switch (local_event) {
        case LocalEvent::kStarted: event.type = EventType::kLocalStarted; break;
        case LocalEvent::kPaused: event.type = EventType::kLocalPaused; break;
        case LocalEvent::kCompleted: event.type = EventType::kLocalCompleted; break;
        case LocalEvent::kStopped: event.type = EventType::kLocalStopped; break;
    }
    Enqueue(event);
}

void MusicPreferenceStatsManager::WorkerEntry(void* context) {
    auto* self = static_cast<MusicPreferenceStatsManager*>(context);
    self->WorkerLoop();
    vTaskDelete(nullptr);
}

void MusicPreferenceStatsManager::WorkerLoop() {
    // Statistics storage is handled only by this independent worker.
    if (!Load()) {
        accepting_events_.store(false);
        ESP_LOGW(kTag, "Statistics file is invalid or unreadable; statistics disabled without modifying it");
        for (;;) {
            Event discarded;
            xQueueReceive(queue_, &discarded, portMAX_DELAY);
        }
    }
    accepting_events_.store(true);
    ready_.store(true);
    ESP_LOGI(kTag, "Independent preference statistics worker ready");

    for (;;) {
        Event event;
        if (xQueueReceive(queue_, &event, portMAX_DELAY) == pdTRUE &&
            accepting_events_.load()) {
            if (ProcessEvent(event) && !SaveSnapshot()) {
                accepting_events_.store(false);
                ESP_LOGE(kTag, "Statistics storage write failed; disabling statistics only");
            }
        }
    }
}

bool MusicPreferenceStatsManager::Load() {
    std::string raw;
    bool missing = false;
    bool from_temp = false;
    if (!ReadFile(kDataPath, raw, missing)) {
        if (!missing) return false;
        bool temp_missing = false;
        if (!ReadFile(kTempPath, raw, temp_missing)) return temp_missing;
        from_temp = true;
    }

    CJsonUniquePtr root(cJSON_Parse(raw.c_str()));
    if (!root || !cJSON_IsObject(root.get())) return false;
    const cJSON* version = cJSON_GetObjectItemCaseSensitive(root.get(), "version");
    const cJSON* songs = cJSON_GetObjectItemCaseSensitive(root.get(), "songs");
    const cJSON* recent = cJSON_GetObjectItemCaseSensitive(root.get(), "recent");
    if (!cJSON_IsNumber(version) || version->valuedouble != 1.0 ||
        !cJSON_IsArray(songs) || !cJSON_IsArray(recent) ||
        cJSON_GetArraySize(songs) > static_cast<int>(kMaxSongs) ||
        cJSON_GetArraySize(recent) > static_cast<int>(kMaxRecent)) return false;

    std::vector<SongStat> parsed_songs;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, songs) {
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(item, "title");
        if (!cJSON_IsObject(item) || !cJSON_IsString(title) || title->valuestring == nullptr ||
            title->valuestring[0] == '\0' || std::strlen(title->valuestring) > 256) return false;
        const cJSON* total_plays = cJSON_GetObjectItemCaseSensitive(item, "total_plays");
        const cJSON* last_played_at = cJSON_GetObjectItemCaseSensitive(item, "last_played_at");
        if (!cJSON_IsNumber(total_plays) || total_plays->valuedouble < 0 ||
            !cJSON_IsNumber(last_played_at) || last_played_at->valuedouble <= kMinTrustedUnix ||
            total_plays->valuedouble > 9007199254740991.0 ||
            last_played_at->valuedouble > 9007199254740991.0) return false;
        SongStat song;
        song.title = title->valuestring;
        song.total_plays = JsonUint64(item, "total_plays", 0);
        song.last_played_at = JsonInt64(item, "last_played_at", 0);
        for (const auto& prior : parsed_songs) {
            if (prior.title == song.title) return false;
        }
        parsed_songs.push_back(std::move(song));
    }

    std::vector<RecentPlay> parsed_recent;
    cJSON_ArrayForEach(item, recent) {
        if (!cJSON_IsObject(item)) return false;
        const cJSON* song_field = cJSON_GetObjectItemCaseSensitive(item, "song");
        const cJSON* source_field = cJSON_GetObjectItemCaseSensitive(item, "source");
        const cJSON* played_field = cJSON_GetObjectItemCaseSensitive(item, "played_at");
        const cJSON* duration_field = cJSON_GetObjectItemCaseSensitive(item, "duration_ms");
        if (!cJSON_IsNumber(song_field) || !cJSON_IsNumber(source_field) ||
            !cJSON_IsNumber(played_field) || !cJSON_IsNumber(duration_field) ||
            duration_field->valuedouble < 0) return false;
        const int64_t song_index = JsonInt64(item, "song", -1);
        const int64_t source = JsonInt64(item, "source", -1);
        const int64_t played_at = JsonInt64(item, "played_at", 0);
        const uint64_t duration = JsonUint64(item, "duration_ms", 0);
        if (song_index < 0 || song_index >= static_cast<int64_t>(parsed_songs.size()) ||
            source < 0 || source > 1 || played_at <= kMinTrustedUnix ||
            duration > std::numeric_limits<uint32_t>::max()) return false;
        parsed_recent.push_back({static_cast<uint16_t>(song_index), played_at,
                                 static_cast<uint32_t>(duration), static_cast<uint8_t>(source)});
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        songs_ = std::move(parsed_songs);
        recent_ = std::move(parsed_recent);
    }
    const int64_t now = TrustedUnixNow();
    if (now > 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto old_size = recent_.size();
        recent_.erase(std::remove_if(recent_.begin(), recent_.end(),
            [now](const RecentPlay& play) { return play.played_at < now - kThirtyDaysSeconds; }),
            recent_.end());
        if (recent_.size() != old_size) from_temp = true;
    }
    if (from_temp && !SaveSnapshot()) return false;
    return true;
}

bool MusicPreferenceStatsManager::SaveSnapshot() {
    std::vector<SongStat> songs;
    std::vector<RecentPlay> recent;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        songs = songs_;
        recent = recent_;
    }

    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON* song_array = cJSON_CreateArray();
    cJSON* recent_array = cJSON_CreateArray();
    if (!root || song_array == nullptr || recent_array == nullptr) {
        if (song_array != nullptr) cJSON_Delete(song_array);
        if (recent_array != nullptr) cJSON_Delete(recent_array);
        return false;
    }
    cJSON_AddNumberToObject(root.get(), "version", 1);
    for (const auto& song : songs) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            cJSON_Delete(song_array);
            cJSON_Delete(recent_array);
            return false;
        }
        cJSON_AddStringToObject(item, "title", song.title.c_str());
        cJSON_AddNumberToObject(item, "total_plays", static_cast<double>(song.total_plays));
        cJSON_AddNumberToObject(item, "last_played_at", static_cast<double>(song.last_played_at));
        cJSON_AddItemToArray(song_array, item);
    }
    for (const auto& play : recent) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            cJSON_Delete(song_array);
            cJSON_Delete(recent_array);
            return false;
        }
        cJSON_AddNumberToObject(item, "song", play.song_index);
        cJSON_AddNumberToObject(item, "played_at", static_cast<double>(play.played_at));
        cJSON_AddNumberToObject(item, "duration_ms", play.duration_ms);
        cJSON_AddNumberToObject(item, "source", play.source);
        cJSON_AddItemToArray(recent_array, item);
    }
    cJSON_AddItemToObject(root.get(), "songs", song_array);
    cJSON_AddItemToObject(root.get(), "recent", recent_array);
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded || std::strlen(encoded.get()) > kMaxFileBytes) return false;
    return WriteAtomically(encoded.get());
}

uint64_t MusicPreferenceStatsManager::ElapsedMs(const ActivePlayback& playback,
                                                uint64_t now_ms) {
    uint64_t elapsed = playback.elapsed_ms;
    if (!playback.paused && playback.segment_started_ms > 0 && now_ms >= playback.segment_started_ms) {
        elapsed += now_ms - playback.segment_started_ms;
    }
    return elapsed;
}

bool MusicPreferenceStatsManager::RecordPlayLocked(const ActivePlayback& playback,
                                                    uint8_t source) {
    const int64_t now = TrustedUnixNow();
    if (playback.title.empty() || playback.started_at <= kMinTrustedUnix ||
        now <= kMinTrustedUnix || playback.started_at > now + 300) return false;

    auto it = std::find_if(songs_.begin(), songs_.end(),
        [&playback](const SongStat& song) { return song.title == playback.title; });
    if (it == songs_.end()) {
        if (songs_.size() >= kMaxSongs) return false;
        songs_.push_back({playback.title, 0, 0});
        it = songs_.end() - 1;
    }
    if (it->total_plays < std::numeric_limits<uint64_t>::max()) ++it->total_plays;
    it->last_played_at = playback.started_at;
    const uint16_t song_index = static_cast<uint16_t>(std::distance(songs_.begin(), it));

    if (playback.started_at >= now - kThirtyDaysSeconds) {
        recent_.push_back({song_index, playback.started_at,
                           static_cast<uint32_t>(std::min<uint64_t>(
                               playback.elapsed_ms,
                               std::numeric_limits<uint32_t>::max())), source});
    }
    recent_.erase(std::remove_if(recent_.begin(), recent_.end(),
        [now](const RecentPlay& play) { return play.played_at < now - kThirtyDaysSeconds; }),
        recent_.end());
    while (recent_.size() > kMaxRecent) recent_.erase(recent_.begin());
    return true;
}

bool MusicPreferenceStatsManager::ProcessEvent(const Event& event) {
    if (event.type == EventType::kLocalStarted || event.type == EventType::kLocalPaused ||
        event.type == EventType::kLocalCompleted || event.type == EventType::kLocalStopped) {
        std::string title;
        if (event.folder > 0) MusicIndexManager::GetTrackName(event.folder,
                                                               static_cast<uint8_t>(event.track), title);
        return ProcessLocalEvent(event, title);
    }
    return ProcessNetworkEvent(event);
}

bool MusicPreferenceStatsManager::ProcessNetworkEvent(const Event& event) {
    bool persisted = false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (event.type == EventType::kNetworkStarted) {
        const std::string title = event.title;
        if (title.empty()) return false;
        if (event.continuation && network_active_.active &&
            network_active_.title == title) {
            if (!network_active_.paused) {
                network_active_.elapsed_ms = ElapsedMs(network_active_, event.monotonic_ms);
            }
            network_active_.session_id = event.session_id;
            network_active_.paused = false;
            network_active_.segment_started_ms = event.monotonic_ms;
            return false;
        }
        if (network_active_.active) {
            const uint64_t elapsed = ElapsedMs(network_active_, event.monotonic_ms);
            network_active_.elapsed_ms = elapsed;
            network_active_.paused = true;
            if (!network_active_.excluded_from_stats && elapsed >= kValidPlaybackMs) {
                persisted = RecordPlayLocked(network_active_, 0);
            }
            network_active_ = {};
        }
        network_active_.active = true;
        network_active_.session_id = event.session_id;
        network_active_.title = title;
        network_active_.track_duration_ms = event.track_duration_ms;
        network_active_.excluded_from_stats = event.excluded_from_stats;
        network_active_.started_at = event.unix_time;
        network_active_.segment_started_ms = event.monotonic_ms;
        return persisted;
    }

    if (!network_active_.active ||
        (event.session_id != 0 && network_active_.session_id != event.session_id)) return false;
    if (event.type == EventType::kNetworkPaused) {
        network_active_.elapsed_ms = ElapsedMs(network_active_, event.monotonic_ms);
        network_active_.paused = true;
        network_active_.segment_started_ms = 0;
        return false;
    }

    network_active_.elapsed_ms = ElapsedMs(network_active_, event.monotonic_ms);
    const bool completed = event.type == EventType::kNetworkCompleted;
    const bool stopped = event.type == EventType::kNetworkStopped;
    const bool short_track = network_active_.track_duration_ms > 0 &&
                             network_active_.track_duration_ms < kValidPlaybackMs;
    if (!network_active_.excluded_from_stats && completed &&
        (network_active_.elapsed_ms >= kValidPlaybackMs || short_track)) {
        persisted = RecordPlayLocked(network_active_, 0);
    } else if (!network_active_.excluded_from_stats && stopped &&
               network_active_.elapsed_ms >= kValidPlaybackMs) {
        persisted = RecordPlayLocked(network_active_, 0);
    }
    network_active_ = {};
    return persisted;
}

bool MusicPreferenceStatsManager::ProcessLocalEvent(const Event& event,
                                                     const std::string& resolved_title) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool matching = local_active_.active && local_active_.folder == event.folder &&
                          local_active_.track == event.track;
    if (event.type == EventType::kLocalStarted) {
        const std::string title = !resolved_title.empty() ? resolved_title :
            (matching ? local_active_.title : std::string());
        if (title.empty()) return false;
        if (matching && local_active_.paused) {
            local_active_.paused = false;
            local_active_.segment_started_ms = event.monotonic_ms;
            return false;
        }
        if (matching && !local_active_.paused) {
            local_active_.elapsed_ms = ElapsedMs(local_active_, event.monotonic_ms);
            local_active_.segment_started_ms = event.monotonic_ms;
            return false;
        }
        bool persisted = false;
        if (local_active_.active) {
            local_active_.elapsed_ms = ElapsedMs(local_active_, event.monotonic_ms);
            if (local_active_.elapsed_ms >= kValidPlaybackMs) {
                persisted = RecordPlayLocked(local_active_, 1);
            }
        }
        local_active_ = {};
        local_active_.active = true;
        local_active_.folder = event.folder;
        local_active_.track = event.track;
        local_active_.title = title;
        local_active_.started_at = event.unix_time;
        local_active_.segment_started_ms = event.monotonic_ms;
        return persisted;
    }
    if (!matching) return false;
    if (event.type == EventType::kLocalPaused) {
        local_active_.elapsed_ms = ElapsedMs(local_active_, event.monotonic_ms);
        local_active_.paused = true;
        local_active_.segment_started_ms = 0;
        return false;
    }
    local_active_.elapsed_ms = ElapsedMs(local_active_, event.monotonic_ms);
    bool persisted = false;
    if (event.type == EventType::kLocalCompleted ||
        (event.type == EventType::kLocalStopped && local_active_.elapsed_ms >= kValidPlaybackMs)) {
        persisted = RecordPlayLocked(local_active_, 1);
    }
    local_active_ = {};
    return persisted;
}

bool MusicPreferenceStatsManager::GetStats(const std::string& view,
                                           const std::string& period, int limit,
                                           std::string& result, std::string& error) const {
    if (!ready_.load()) {
        error = "最喜欢歌曲统计尚未初始化，现有音乐播放不受影响。";
        return false;
    }
    if ((view != "top" && view != "recent") ||
        (period != "all" && period != "30d") || limit < 1 || limit > 100) {
        error = "view 必须为 top/recent，period 必须为 all/30d，limit 必须为 1 到 100。";
        return false;
    }
    const int64_t now = TrustedUnixNow();
    if ((period == "30d" || view == "recent") && now == 0) {
        error = "设备时间尚未校准，暂时无法查询最近30天统计。";
        return false;
    }

    CJsonUniquePtr root(cJSON_CreateObject());
    if (!root) {
        error = "无法创建音乐偏好统计响应。";
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON_AddStringToObject(root.get(), "view", view.c_str());
    cJSON_AddStringToObject(root.get(), "period",
                            view == "recent" ? "30d" : period.c_str());
    cJSON_AddNumberToObject(root.get(), "dropped_events", dropped_events_.load());
    cJSON_AddStringToObject(root.get(), "storage_status",
                            accepting_events_.load() ? "writable" : "degraded");

    if (view == "recent") {
        cJSON* records = cJSON_CreateArray();
        if (records == nullptr) {
            error = "无法创建最近播放记录。";
            return false;
        }
        int count = 0;
        for (auto it = recent_.rbegin(); it != recent_.rend() && count < limit; ++it) {
            if (now == 0 || it->played_at < now - kThirtyDaysSeconds) continue;
            if (it->song_index >= songs_.size()) continue;
            cJSON* item = cJSON_CreateObject();
            if (item == nullptr) {
                cJSON_Delete(records);
                error = "无法创建播放记录项。";
                return false;
            }
            cJSON_AddStringToObject(item, "title", songs_[it->song_index].title.c_str());
            cJSON_AddNumberToObject(item, "played_at", static_cast<double>(it->played_at));
            cJSON_AddNumberToObject(item, "duration_ms", it->duration_ms);
            cJSON_AddStringToObject(item, "source", it->source == 0 ? "network" : "tf_card");
            cJSON_AddItemToArray(records, item);
            ++count;
        }
        cJSON_AddNumberToObject(root.get(), "count", count);
        cJSON_AddItemToObject(root.get(), "records", records);
    } else {
        std::vector<uint64_t> recent_counts(songs_.size(), 0);
        if (period == "30d") {
            for (const auto& play : recent_) {
                if (play.song_index < recent_counts.size() &&
                    play.played_at >= now - kThirtyDaysSeconds) {
                    ++recent_counts[play.song_index];
                }
            }
        }
        std::vector<size_t> order;
        for (size_t i = 0; i < songs_.size(); ++i) {
            const uint64_t count = period == "all" ? songs_[i].total_plays : recent_counts[i];
            if (count > 0) order.push_back(i);
        }
        std::stable_sort(order.begin(), order.end(), [&](size_t left, size_t right) {
            const uint64_t left_count = period == "all" ? songs_[left].total_plays : recent_counts[left];
            const uint64_t right_count = period == "all" ? songs_[right].total_plays : recent_counts[right];
            if (left_count != right_count) return left_count > right_count;
            return songs_[left].last_played_at > songs_[right].last_played_at;
        });
        cJSON* songs = cJSON_CreateArray();
        if (songs == nullptr) {
            error = "无法创建歌曲排名。";
            return false;
        }
        int rank = 0;
        for (size_t index : order) {
            if (rank >= limit) break;
            cJSON* item = cJSON_CreateObject();
            if (item == nullptr) {
                cJSON_Delete(songs);
                error = "无法创建歌曲排名项。";
                return false;
            }
            const uint64_t count = period == "all" ? songs_[index].total_plays : recent_counts[index];
            cJSON_AddNumberToObject(item, "rank", ++rank);
            cJSON_AddStringToObject(item, "title", songs_[index].title.c_str());
            cJSON_AddNumberToObject(item, "play_count", static_cast<double>(count));
            cJSON_AddNumberToObject(item, "total_plays", static_cast<double>(songs_[index].total_plays));
            cJSON_AddNumberToObject(item, "last_played_at", static_cast<double>(songs_[index].last_played_at));
            cJSON_AddItemToArray(songs, item);
        }
        cJSON_AddNumberToObject(root.get(), "count", rank);
        cJSON_AddItemToObject(root.get(), "songs", songs);
    }

    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded) {
        error = "无法编码音乐偏好统计响应。";
        return false;
    }
    result = encoded.get();
    return true;
}
