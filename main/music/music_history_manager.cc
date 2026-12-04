#include "music_history_manager.h"

#include <algorithm>
#include <ctime>
#include <cstring>
#include <limits>
#include <utility>

#include <cJSON.h>
#include <esp_log.h>

#include "cjson_utils.h"
#include "reminder_storage.h"

namespace {
constexpr char kTag[] = "MusicHistory";
constexpr int kJsonVersion = 1;
constexpr int64_t kMinTrustedUnix = 1735689600;  // 2025-01-01 UTC
constexpr size_t kMaxHistoryBytes = 64 * 1024;

int64_t TrustedUnixNow() {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    return now > kMinTrustedUnix ? now : 0;
}

const char* ResultName(MusicPlayer::Result result) {
    switch (result) {
        case MusicPlayer::Result::kCompleted: return "completed";
        case MusicPlayer::Result::kStopped: return "stopped";
        case MusicPlayer::Result::kPaused: return "active";
        case MusicPlayer::Result::kHttpError:
        case MusicPlayer::Result::kInvalidResponse:
        case MusicPlayer::Result::kAudioError:
        case MusicPlayer::Result::kTaskCreateFailed: return "failed";
    }
    return "failed";
}

bool IsValidResult(const std::string& value) {
    return value == "active" || value == "completed" || value == "stopped" ||
           value == "failed" || value == "replaced" ||
           value == "interrupted_by_reboot";
}

int64_t JsonInt64(const cJSON* object, const char* key, int64_t fallback) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
        item->valuedouble > static_cast<double>(std::numeric_limits<int64_t>::max())) {
        return fallback;
    }
    return static_cast<int64_t>(item->valuedouble);
}

uint64_t JsonUint64(const cJSON* object, const char* key, uint64_t fallback) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (!cJSON_IsNumber(item) || item->valuedouble < 0 ||
        item->valuedouble > static_cast<double>(std::numeric_limits<uint64_t>::max())) {
        return fallback;
    }
    return static_cast<uint64_t>(item->valuedouble);
}
}  // namespace

void MusicHistoryManager::Init() {
    storage_ready_ = ReminderStorage::IsReady();
    if (!storage_ready_) {
        ESP_LOGE(kTag, "Shared LittleFS is not ready; music history is disabled");
        return;
    }
    if (!Load()) {
        ESP_LOGW(kTag, "Music history could not be loaded; keeping history unavailable");
        storage_ready_ = false;
        return;
    }

    const int64_t now_unix = TrustedUnixNow();
    const uint64_t now_mono = 0;  // Monotonic time restarts at boot; only wall time can recover a segment.
    bool recovered = false;
    for (auto& record : records_) {
        if (!record.active) continue;
        if (record.segment_active && now_unix > 0 && record.segment_started_unix > 0 &&
            now_unix >= record.segment_started_unix) {
            uint64_t elapsed = static_cast<uint64_t>(now_unix - record.segment_started_unix) * 1000;
            if (record.track_duration_ms > 0) {
                elapsed = std::min<uint64_t>(elapsed, record.track_duration_ms);
            }
            record.duration_ms += elapsed;
            if (record.track_duration_ms > 0) {
                record.duration_ms = std::min<uint64_t>(record.duration_ms,
                                                        record.track_duration_ms);
            }
        }
        record.segment_active = false;
        record.segment_started_monotonic_ms = now_mono;
        record.active = false;
        record.result = "interrupted_by_reboot";
        record.ended_at = now_unix;
        recovered = true;
        ESP_LOGW(kTag, "Recovered unfinished music history record %u as interrupted_by_reboot",
                 record.id);
    }
    if (recovered && !Save()) {
        ESP_LOGE(kTag, "Could not persist recovered music history records");
    }
    Prune();
}

bool MusicHistoryManager::Load() {
    std::string raw;
    bool not_found = false;
    if (!ReminderStorage::ReadMusicHistory(raw, not_found)) {
        if (not_found) {
            records_.clear();
            next_id_ = 1;
            return true;
        }
        return false;
    }
    const bool recovered_temp_file = not_found;
    if (raw.empty() || raw.size() > kMaxHistoryBytes) return false;

    CJsonUniquePtr root(cJSON_Parse(raw.c_str()));
    if (!root || !cJSON_IsObject(root.get())) return false;
    const cJSON* version = cJSON_GetObjectItem(root.get(), "version");
    const cJSON* array = cJSON_GetObjectItem(root.get(), "records");
    if (!cJSON_IsNumber(version) || version->valueint != kJsonVersion ||
        !cJSON_IsArray(array) || cJSON_GetArraySize(array) > static_cast<int>(kMaxRecords)) {
        return false;
    }

    std::vector<Record> parsed;
    uint32_t candidate_next_id = 1;
    for (const cJSON* item = array->child; item != nullptr; item = item->next) {
        if (!cJSON_IsObject(item)) return false;
        const cJSON* song_id = cJSON_GetObjectItem(item, "song_id");
        const cJSON* title = cJSON_GetObjectItem(item, "title");
        const cJSON* result = cJSON_GetObjectItem(item, "result");
        const int64_t id = JsonInt64(item, "id", 0);
        if (!cJSON_IsString(song_id) || song_id->valuestring == nullptr ||
            !cJSON_IsString(title) || title->valuestring == nullptr ||
            !cJSON_IsString(result) || result->valuestring == nullptr ||
            id <= 0 || id >= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
            return false;
        }
        Record record;
        record.id = static_cast<uint32_t>(id);
        record.song_id = song_id->valuestring;
        record.title = title->valuestring;
        record.started_at = JsonInt64(item, "started_at", 0);
        record.ended_at = JsonInt64(item, "ended_at", 0);
        record.duration_ms = JsonUint64(item, "duration_ms", 0);
        record.reminder_interruptions = static_cast<uint32_t>(
            std::min<uint64_t>(JsonUint64(item, "reminder_interruptions", 0),
                               std::numeric_limits<uint32_t>::max()));
        record.conversation_interruptions = static_cast<uint32_t>(
            std::min<uint64_t>(JsonUint64(item, "conversation_interruptions", 0),
                               std::numeric_limits<uint32_t>::max()));
        record.user_pauses = static_cast<uint32_t>(
            std::min<uint64_t>(JsonUint64(item, "user_pauses", 0),
                               std::numeric_limits<uint32_t>::max()));
        record.result = result->valuestring;
        record.active = cJSON_IsTrue(cJSON_GetObjectItem(item, "active"));
        record.segment_active = cJSON_IsTrue(cJSON_GetObjectItem(item, "segment_active"));
        record.segment_started_unix = JsonInt64(item, "segment_started_unix", 0);
        record.track_duration_ms = static_cast<uint32_t>(
            std::min<uint64_t>(JsonUint64(item, "track_duration_ms", 0), std::numeric_limits<uint32_t>::max()));
        if (!IsValidResult(record.result) || record.song_id.empty() || record.title.empty()) {
            return false;
        }
        for (const auto& prior : parsed) {
            if (prior.id == record.id) return false;
        }
        candidate_next_id = std::max(candidate_next_id, record.id + 1);
        parsed.push_back(std::move(record));
    }
    records_ = std::move(parsed);
    next_id_ = candidate_next_id;
    if (recovered_temp_file && !Save()) {
        ESP_LOGE(kTag, "Validated temporary music history file could not be promoted");
        return false;
    }
    return true;
}

bool MusicHistoryManager::Save() const {
    if (!storage_ready_) return false;
    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON* array = cJSON_CreateArray();
    if (!root || array == nullptr) {
        if (array != nullptr) cJSON_Delete(array);
        return false;
    }
    cJSON_AddNumberToObject(root.get(), "version", kJsonVersion);
    for (const auto& record : records_) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            cJSON_Delete(array);
            return false;
        }
        cJSON_AddNumberToObject(item, "id", record.id);
        cJSON_AddStringToObject(item, "song_id", record.song_id.c_str());
        cJSON_AddStringToObject(item, "title", record.title.c_str());
        cJSON_AddNumberToObject(item, "started_at", static_cast<double>(record.started_at));
        cJSON_AddNumberToObject(item, "ended_at", static_cast<double>(record.ended_at));
        cJSON_AddNumberToObject(item, "duration_ms", static_cast<double>(record.duration_ms));
        cJSON_AddNumberToObject(item, "reminder_interruptions", record.reminder_interruptions);
        cJSON_AddNumberToObject(item, "conversation_interruptions", record.conversation_interruptions);
        cJSON_AddNumberToObject(item, "user_pauses", record.user_pauses);
        cJSON_AddStringToObject(item, "result", record.result.c_str());
        cJSON_AddBoolToObject(item, "active", record.active);
        cJSON_AddBoolToObject(item, "segment_active", record.segment_active);
        cJSON_AddNumberToObject(item, "segment_started_unix",
                                static_cast<double>(record.segment_started_unix));
        cJSON_AddNumberToObject(item, "track_duration_ms", record.track_duration_ms);
        cJSON_AddItemToArray(array, item);
    }
    cJSON_AddItemToObject(root.get(), "records", array);
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded || std::strlen(encoded.get()) > kMaxHistoryBytes) return false;
    if (!ReminderStorage::WriteMusicHistoryAtomically(encoded.get())) {
        ESP_LOGE(kTag, "Failed to persist music history");
        return false;
    }
    return true;
}

void MusicHistoryManager::CloseSegment(Record& record, int64_t now_unix,
                                      uint64_t now_monotonic_ms) {
    if (!record.segment_active) return;
    if (now_monotonic_ms >= record.segment_started_monotonic_ms) {
        record.duration_ms += now_monotonic_ms - record.segment_started_monotonic_ms;
        if (record.track_duration_ms > 0) {
            record.duration_ms = std::min<uint64_t>(record.duration_ms, record.track_duration_ms);
        }
    }
    record.segment_active = false;
    record.segment_started_monotonic_ms = 0;
    record.segment_started_unix = 0;
    (void)now_unix;
}

void MusicHistoryManager::Finalize(Record& record, const char* result, int64_t now_unix,
                                   uint64_t now_monotonic_ms) {
    CloseSegment(record, now_unix, now_monotonic_ms);
    record.active = false;
    record.result = result;
    record.ended_at = now_unix;
}

void MusicHistoryManager::OnPlaybackStarted(const MusicPlayer::Track& track, int64_t now_unix,
                                            uint64_t now_monotonic_ms) {
    if (!storage_ready_ || track.id.empty() || track.title.empty()) return;
    if (!records_.empty() && records_.back().active) {
        Record& current = records_.back();
        if (current.song_id != track.id) {
            Finalize(current, "replaced", now_unix, now_monotonic_ms);
        } else {
            current.segment_active = true;
            current.segment_started_monotonic_ms = now_monotonic_ms;
            current.segment_started_unix = now_unix;
            current.result = "active";
            if (!Save()) ESP_LOGE(kTag, "Could not persist resumed music history segment");
            return;
        }
    }

    Record record;
    record.id = next_id_++;
    if (next_id_ == 0) next_id_ = 1;
    record.song_id = track.id;
    record.title = track.title;
    record.started_at = now_unix;
    record.result = "active";
    record.active = true;
    record.segment_active = true;
    record.segment_started_monotonic_ms = now_monotonic_ms;
    record.segment_started_unix = now_unix;
    record.track_duration_ms = track.duration_ms;
    records_.push_back(std::move(record));
    Prune();
    if (!Save()) ESP_LOGE(kTag, "Could not persist newly started music history record");
}

void MusicHistoryManager::OnPlaybackFinished(const MusicPlayer::Track& track,
                                             MusicPlayer::Result result, int64_t now_unix,
                                             uint64_t now_monotonic_ms, PauseReason pause_reason) {
    if (!storage_ready_) return;
    if (records_.empty() || !records_.back().active ||
        records_.back().song_id != track.id) {
        if (result == MusicPlayer::Result::kHttpError ||
            result == MusicPlayer::Result::kInvalidResponse ||
            result == MusicPlayer::Result::kAudioError ||
            result == MusicPlayer::Result::kTaskCreateFailed) {
            Record failed;
            failed.id = next_id_++;
            failed.song_id = track.id;
            failed.title = track.title;
            failed.ended_at = now_unix;
            failed.result = "failed";
            failed.track_duration_ms = track.duration_ms;
            records_.push_back(std::move(failed));
            Prune();
            if (!Save()) ESP_LOGE(kTag, "Could not persist failed music attempt");
        }
        return;
    }

    Record& record = records_.back();
    if (result == MusicPlayer::Result::kPaused) {
        CloseSegment(record, now_unix, now_monotonic_ms);
        switch (pause_reason) {
            case PauseReason::kReminder: ++record.reminder_interruptions; break;
            case PauseReason::kConversation: ++record.conversation_interruptions; break;
            case PauseReason::kUser: ++record.user_pauses; break;
            case PauseReason::kNone: break;
        }
        record.result = "active";
    } else {
        Finalize(record, ResultName(result), now_unix, now_monotonic_ms);
        Prune();
    }
    if (!Save()) ESP_LOGE(kTag, "Could not persist music playback result");
}

void MusicHistoryManager::FinalizeActive(const char* result, int64_t now_unix,
                                         uint64_t now_monotonic_ms) {
    if (!storage_ready_ || records_.empty() || !records_.back().active) return;
    Finalize(records_.back(), result, now_unix, now_monotonic_ms);
    Prune();
    if (!Save()) ESP_LOGE(kTag, "Could not persist finalized music history record");
}

std::vector<MusicHistoryManager::Record> MusicHistoryManager::GetLatest(size_t limit) const {
    limit = std::min(limit, kMaxRecords);
    const size_t count = std::min(limit, records_.size());
    return std::vector<Record>(records_.end() - count, records_.end());
}

void MusicHistoryManager::Prune() {
    while (records_.size() > kMaxRecords) {
        auto it = std::find_if(records_.begin(), records_.end(),
                               [](const Record& record) { return !record.active; });
        if (it == records_.end()) break;
        records_.erase(it);
    }
}
