#include "reminder_manager.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cmath>

#include "cjson_utils.h"
#include "settings.h"
#include "reminder_storage.h"

#define TAG "Reminder"

namespace {

constexpr size_t kMaxTasks = 16;
constexpr size_t kMaxTextBytes = 120;
constexpr size_t kMaxSongIdBytes = 128;
constexpr int64_t kMinTrustedUnix = 1735689600;
constexpr int64_t kLateGraceSeconds = 300;
constexpr const char* kNvsNamespace = "reminder_tasks";
constexpr const char* kNvsKey = "tasks_v1";
constexpr int kJsonVersion = 1;
constexpr size_t kMaxRestoreEntries = 4 * kMaxTasks;

bool IsBlank(const std::string& text) {
    for (unsigned char c : text) {
        if (std::isspace(c) == 0) {
            return false;
        }
    }
    return true;
}

bool ParseTypeName(const char* name, ReminderType& type) {
    if (name == nullptr) return false;
    if (std::strcmp(name, "relative") == 0) type = ReminderType::kRelative;
    else if (std::strcmp(name, "absolute") == 0) type = ReminderType::kAbsolute;
    else if (std::strcmp(name, "daily") == 0) type = ReminderType::kDaily;
    else if (std::strcmp(name, "weekly") == 0) type = ReminderType::kWeekly;
    else return false;
    return true;
}

bool ParseStateName(const char* name, ReminderState& state) {
    if (name == nullptr) return false;
    if (std::strcmp(name, "pending") == 0) state = ReminderState::kPending;
    else if (std::strcmp(name, "due") == 0) state = ReminderState::kDue;
    else if (std::strcmp(name, "playing") == 0) state = ReminderState::kPlaying;
    else if (std::strcmp(name, "awaiting_response") == 0) state = ReminderState::kAwaitingResponse;
    else if (std::strcmp(name, "completed") == 0) state = ReminderState::kCompleted;
    else if (std::strcmp(name, "cancelled") == 0) state = ReminderState::kCancelled;
    else if (std::strcmp(name, "paused") == 0) state = ReminderState::kPaused;
    else return false;
    return true;
}

int64_t JsonNumber(const cJSON* object, const char* key, int64_t fallback) {
    const cJSON* item = cJSON_GetObjectItem(object, key);
    if (!cJSON_IsNumber(item)) return fallback;
    return static_cast<int64_t>(item->valuedouble);
}

}  // namespace

ReminderManager::ReminderManager() { ESP_LOGI(TAG, "ReminderManager created"); }
ReminderManager::~ReminderManager() = default;

uint64_t ReminderManager::NowMonotonicMs() {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}
int64_t ReminderManager::NowUnixSeconds() { return static_cast<int64_t>(time(nullptr)); }
bool ReminderManager::IsSystemTimeSynced() { return NowUnixSeconds() > kMinTrustedUnix; }
bool ReminderManager::IsRecurring(ReminderType type) {
    return type == ReminderType::kDaily || type == ReminderType::kWeekly;
}

const char* ReminderManager::StateName(ReminderState state) {
    switch (state) {
        case ReminderState::kPending: return "pending";
        case ReminderState::kDue: return "due";
        case ReminderState::kPlaying: return "playing";
        case ReminderState::kAwaitingResponse: return "awaiting_response";
        case ReminderState::kCompleted: return "completed";
        case ReminderState::kCancelled: return "cancelled";
        case ReminderState::kPaused: return "paused";
    }
    return "unknown";
}

const char* ReminderManager::ActionName(ReminderAction action) {
    switch (action) {
        case ReminderAction::kSpeak: return "speak";
        case ReminderAction::kPlayMusic: return "play_music";
        case ReminderAction::kPlayTfMusic: return "play_tf_music";
        case ReminderAction::kUnsupported: return "unsupported";
    }
    return "unsupported";
}

const char* ReminderManager::TypeName(ReminderType type) {
    switch (type) {
        case ReminderType::kRelative: return "relative";
        case ReminderType::kAbsolute: return "absolute";
        case ReminderType::kDaily: return "daily";
        case ReminderType::kWeekly: return "weekly";
    }
    return "unknown";
}

int64_t ReminderManager::ComputeNextDaily(int hour, int minute, int64_t after_unix) {
    std::time_t base = static_cast<std::time_t>(after_unix);
    struct tm local = {};
    if (localtime_r(&base, &local) == nullptr) return 0;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    std::time_t candidate = mktime(&local);
    if (candidate == static_cast<std::time_t>(-1)) return 0;
    if (static_cast<int64_t>(candidate) > after_unix) return static_cast<int64_t>(candidate);
    struct tm next = {};
    if (localtime_r(&candidate, &next) == nullptr) return 0;
    next.tm_mday += 1;
    next.tm_hour = hour;
    next.tm_min = minute;
    next.tm_sec = 0;
    next.tm_isdst = -1;
    candidate = mktime(&next);
    if (candidate == static_cast<std::time_t>(-1)) return 0;
    return static_cast<int64_t>(candidate);
}

int64_t ReminderManager::ComputeNextWeekly(int weekday, int hour, int minute, int64_t after_unix) {
    std::time_t base = static_cast<std::time_t>(after_unix);
    struct tm local = {};
    if (localtime_r(&base, &local) == nullptr) return 0;
    const int delta_days = (weekday - local.tm_wday + 7) % 7;
    local.tm_mday += delta_days;
    local.tm_hour = hour;
    local.tm_min = minute;
    local.tm_sec = 0;
    local.tm_isdst = -1;
    std::time_t candidate = mktime(&local);
    if (candidate == static_cast<std::time_t>(-1)) return 0;
    if (static_cast<int64_t>(candidate) > after_unix) return static_cast<int64_t>(candidate);
    struct tm next = {};
    if (localtime_r(&candidate, &next) == nullptr) return 0;
    next.tm_mday += 7;
    next.tm_hour = hour;
    next.tm_min = minute;
    next.tm_sec = 0;
    next.tm_isdst = -1;
    candidate = mktime(&next);
    if (candidate == static_cast<std::time_t>(-1)) return 0;
    return static_cast<int64_t>(candidate);
}

int64_t ReminderManager::ComputeNextTrigger(const ReminderTask& task, int64_t after_unix) {
    switch (task.type) {
        case ReminderType::kDaily:
            return ComputeNextDaily(task.daily_hour, task.daily_minute, after_unix);
        case ReminderType::kWeekly:
            return ComputeNextWeekly(task.weekly_weekday, task.weekly_hour, task.weekly_minute,
                                     after_unix);
        default:
            return 0;
    }
}

std::string ReminderManager::BuildSchedule(ReminderType type, uint64_t delay_ms,
                                           int64_t trigger_unix, int hour, int minute,
                                           int day_offset, int year, int month, int day,
                                           int daily_hour, int daily_minute, int weekly_weekday,
                                           int weekly_hour, int weekly_minute,
                                           uint64_t created_ms, ReminderTask& task) {
    task.type = type;
    task.recurring_active = IsRecurring(type);
    task.trigger_ms = 0;
    task.trigger_unix = 0;
    task.daily_hour = 0;
    task.daily_minute = 0;
    task.weekly_weekday = 0;
    task.weekly_hour = 0;
    task.weekly_minute = 0;

    switch (type) {
        case ReminderType::kRelative: {
            if (delay_ms == 0) return "invalid-time";
            task.trigger_ms = created_ms + delay_ms;
            if (task.trigger_ms < created_ms) return "invalid-time";
            // Persist a wall-clock deadline as well as the boot-local monotonic deadline.
            // The Unix deadline lets a reboot account for time spent powered off.
            if (IsSystemTimeSynced()) {
                const uint64_t delay_seconds = delay_ms / 1000 + (delay_ms % 1000 != 0 ? 1 : 0);
                const int64_t now_unix = NowUnixSeconds();
                if (now_unix <= 0 ||
                    delay_seconds > static_cast<uint64_t>(INT64_MAX - now_unix))
                    return "invalid-time";
                task.trigger_unix = now_unix + static_cast<int64_t>(delay_seconds);
            }
            task.recurring_active = false;
            return "";
        }
        case ReminderType::kAbsolute: {
            if (!IsSystemTimeSynced()) return "time-not-synced";
            const bool has_hour = hour >= 0 && hour <= 23;
            const bool has_minute = minute >= 0 && minute <= 59;
            if (has_hour != has_minute) return "hour-minute-required";
            const bool any_date = year != 0 || month != 0 || day != 0;
            const bool has_date = year > 0 && month >= 1 && month <= 12 && day >= 1 && day <= 31;
            if (any_date && !has_date) return "invalid-date";
            const bool has_day_offset = day_offset >= 0 && day_offset <= 2;
            if (has_date && has_day_offset) return "date-and-day-offset-conflict";
            if (has_date && !has_hour) return "hour-minute-required";
            if (has_hour) {
                const int64_t now_unix = NowUnixSeconds();
                const std::time_t now = static_cast<std::time_t>(now_unix);
                struct tm target = {};
                if (localtime_r(&now, &target) == nullptr) return "invalid-time";
                target.tm_hour = hour; target.tm_min = minute; target.tm_sec = 0; target.tm_isdst = -1;
                if (has_date) {
                    target.tm_year = year - 1900; target.tm_mon = month - 1; target.tm_mday = day;
                    const std::time_t candidate = mktime(&target);
                    if (candidate == static_cast<std::time_t>(-1)) return "invalid-date";
                    struct tm check = {};
                    if (localtime_r(&candidate, &check) == nullptr ||
                        check.tm_year != year - 1900 || check.tm_mon != month - 1 ||
                        check.tm_mday != day || check.tm_hour != hour ||
                        check.tm_min != minute || check.tm_sec != 0) return "invalid-date";
                    if (static_cast<int64_t>(candidate) <= now_unix) return "time-in-past";
                    task.trigger_unix = static_cast<int64_t>(candidate);
                } else {
                    const int effective_offset = has_day_offset ? day_offset : 0;
                    target.tm_mday += effective_offset;
                    std::time_t candidate = mktime(&target);
                    if (candidate == static_cast<std::time_t>(-1)) return "invalid-time";
                    if (effective_offset == 0 && static_cast<int64_t>(candidate) <= now_unix) {
                        target.tm_mday += 1; target.tm_isdst = -1;
                        candidate = mktime(&target);
                        if (candidate == static_cast<std::time_t>(-1)) return "invalid-time";
                    }
                    if (static_cast<int64_t>(candidate) <= now_unix) return "time-in-past";
                    task.trigger_unix = static_cast<int64_t>(candidate);
                }
                task.recurring_active = false;
                return "";
            }
            // Compatibility-only path for older callers using a Unix timestamp.
            if (any_date || has_day_offset || trigger_unix <= 0) return "invalid-time";
            task.trigger_unix = trigger_unix;
            task.recurring_active = false;
            return "";
        }
        case ReminderType::kDaily: {
            if (!IsSystemTimeSynced()) return "time-not-synced";
            if (daily_hour < 0 || daily_hour > 23 || daily_minute < 0 || daily_minute > 59)
                return "invalid-time";
            const int64_t next = ComputeNextDaily(daily_hour, daily_minute, NowUnixSeconds());
            if (next <= 0) return "invalid-time";
            task.daily_hour = daily_hour;
            task.daily_minute = daily_minute;
            task.trigger_unix = next;
            return "";
        }
        case ReminderType::kWeekly: {
            if (!IsSystemTimeSynced()) return "time-not-synced";
            if (weekly_weekday < 0 || weekly_weekday > 6 || weekly_hour < 0 || weekly_hour > 23 ||
                weekly_minute < 0 || weekly_minute > 59)
                return "invalid-time";
            const int64_t next =
                ComputeNextWeekly(weekly_weekday, weekly_hour, weekly_minute, NowUnixSeconds());
            if (next <= 0) return "invalid-time";
            task.weekly_weekday = weekly_weekday;
            task.weekly_hour = weekly_hour;
            task.weekly_minute = weekly_minute;
            task.trigger_unix = next;
            return "";
        }
    }
    return "invalid-time";
}

namespace {

bool ParseStoredTask(const cJSON* item, ReminderTask& task) {
    if (!cJSON_IsObject(item)) return false;
    const cJSON* id = cJSON_GetObjectItem(item, "id");
    const cJSON* text = cJSON_GetObjectItem(item, "text");
    const cJSON* type = cJSON_GetObjectItem(item, "type");
    const cJSON* state = cJSON_GetObjectItem(item, "state");
    if (!cJSON_IsNumber(id) || !cJSON_IsString(text) || !cJSON_IsString(type) ||
        !cJSON_IsString(state))
        return false;
    const double raw_id = id->valuedouble;
    if (raw_id < 1 || raw_id > static_cast<double>(UINT32_MAX)) return false;
    task = ReminderTask{};
    task.id = static_cast<uint32_t>(raw_id);
    task.text = text->valuestring != nullptr ? text->valuestring : "";
    if (task.text.empty() || task.text.size() > kMaxTextBytes || IsBlank(task.text)) return false;
    if (!ParseTypeName(type->valuestring, task.type) ||
        !ParseStateName(state->valuestring, task.state))
        return false;
    task.recurring_active = cJSON_IsTrue(cJSON_GetObjectItem(item, "recurring_active"));
    task.trigger_ms = static_cast<uint64_t>(JsonNumber(item, "trigger_ms", 0));
    task.trigger_unix = JsonNumber(item, "trigger_unix", 0);
    task.created_ms = static_cast<uint64_t>(JsonNumber(item, "created_ms", 0));
    const cJSON* stored_retry_count = cJSON_GetObjectItem(item, "retry_count");
    double retry_count = cJSON_IsNumber(stored_retry_count) ? stored_retry_count->valuedouble : 0.0;
    if (!std::isfinite(retry_count)) retry_count = 0.0;
    task.retry_count = static_cast<uint8_t>(std::clamp(retry_count, 0.0, 255.0));
    task.last_fired_unix = JsonNumber(item, "last_fired_unix", 0);
    const cJSON* stored_action = cJSON_GetObjectItem(item, "action");
    if (stored_action != nullptr) {
        if (!cJSON_IsString(stored_action) || stored_action->valuestring == nullptr) return false;
        if (std::strcmp(stored_action->valuestring, "speak") == 0) {
            task.action = ReminderAction::kSpeak;
        } else if (std::strcmp(stored_action->valuestring, "play_music") == 0) {
            task.action = ReminderAction::kPlayMusic;
        } else if (std::strcmp(stored_action->valuestring, "play_tf_music") == 0) {
            task.action = ReminderAction::kPlayTfMusic;
        } else {
            task.action = ReminderAction::kUnsupported;
        }
    }
    const cJSON* stored_song_id = cJSON_GetObjectItem(item, "song_id");
    if (stored_song_id != nullptr) {
        if (!cJSON_IsString(stored_song_id)) return false;
        task.song_id = stored_song_id->valuestring != nullptr ? stored_song_id->valuestring : "";
    }
    task.tf_folder = static_cast<int>(JsonNumber(item, "tf_folder", 0));
    task.tf_track = static_cast<int>(JsonNumber(item, "tf_track", 0));
    if ((task.action == ReminderAction::kPlayMusic &&
         (task.song_id.empty() || task.song_id.size() > kMaxSongIdBytes ||
          task.tf_folder != 0 || task.tf_track != 0)) ||
        (task.action == ReminderAction::kPlayTfMusic &&
         (!task.song_id.empty() || task.tf_folder < 1 || task.tf_folder > 99 ||
          task.tf_track < 1 || task.tf_track > 255)) ||
        (task.action == ReminderAction::kSpeak &&
         (!task.song_id.empty() || task.tf_folder != 0 || task.tf_track != 0))) {
        task.action = ReminderAction::kUnsupported;
    }
    task.daily_hour = static_cast<int>(JsonNumber(item, "daily_hour", 0));
    task.daily_minute = static_cast<int>(JsonNumber(item, "daily_minute", 0));
    task.weekly_weekday = static_cast<int>(JsonNumber(item, "weekly_weekday", 0));
    task.weekly_hour = static_cast<int>(JsonNumber(item, "weekly_hour", 0));
    task.weekly_minute = static_cast<int>(JsonNumber(item, "weekly_minute", 0));

    const bool recurring_type =
        task.type == ReminderType::kDaily || task.type == ReminderType::kWeekly;
    const bool finished =
        task.state == ReminderState::kCompleted || task.state == ReminderState::kCancelled;
    if (!recurring_type) task.recurring_active = false;
    switch (task.type) {
        case ReminderType::kRelative:
            return task.trigger_ms > 0;
        case ReminderType::kAbsolute:
            return task.trigger_unix > 0;
        case ReminderType::kDaily:
            if (task.trigger_unix <= 0 || task.daily_hour < 0 || task.daily_hour > 23 ||
                task.daily_minute < 0 || task.daily_minute > 59)
                return false;
            task.recurring_active = !finished;
            return true;
        case ReminderType::kWeekly:
            if (task.trigger_unix <= 0 || task.weekly_weekday < 0 || task.weekly_weekday > 6 ||
                task.weekly_hour < 0 || task.weekly_hour > 23 || task.weekly_minute < 0 ||
                task.weekly_minute > 59)
                return false;
            task.recurring_active = !finished;
            return true;
    }
    return false;
}

}  // namespace

bool ReminderManager::LoadLocked() {
    tasks_.clear();
    next_id_ = 1;

    auto parse_tasks = [this](const std::string& raw) -> bool {
        tasks_.clear();
        next_id_ = 1;
        if (raw.empty()) return false;

        CJsonUniquePtr root(cJSON_Parse(raw.c_str()));
        if (root == nullptr || !cJSON_IsObject(root.get())) {
            ESP_LOGW(TAG, "Stored reminders are not a valid JSON object");
            return false;
        }
        const cJSON* version = cJSON_GetObjectItem(root.get(), "version");
        if (!cJSON_IsNumber(version) || version->valueint != kJsonVersion) {
            ESP_LOGW(TAG, "Stored reminders have an unsupported version");
            return false;
        }
        const cJSON* array = cJSON_GetObjectItem(root.get(), "tasks");
        if (!cJSON_IsArray(array)) {
            ESP_LOGW(TAG, "Stored reminder tasks field is not an array");
            return false;
        }

        std::vector<ReminderTask> parsed;
        parsed.reserve(std::min(static_cast<size_t>(cJSON_GetArraySize(array)), kMaxRestoreEntries));
        std::vector<uint32_t> seen_ids;
        seen_ids.reserve(std::min(static_cast<size_t>(cJSON_GetArraySize(array)), kMaxRestoreEntries));
        uint32_t candidate_next_id = 1;
        size_t entry_count = 0;
        for (const cJSON* item = array->child; item != nullptr; item = item->next) {
            if (++entry_count > kMaxRestoreEntries) {
                ESP_LOGE(TAG, "Stored reminder list exceeds the %u-entry recovery limit",
                         static_cast<unsigned>(kMaxRestoreEntries));
                return false;
            }
            ReminderTask task;
            if (!ParseStoredTask(item, task) || task.id == UINT32_MAX) {
                ESP_LOGE(TAG, "Stored reminder list contains an invalid entry; rejecting the entire file");
                return false;
            }
            if (std::find(seen_ids.begin(), seen_ids.end(), task.id) != seen_ids.end()) {
                ESP_LOGE(TAG, "Stored reminder list contains duplicate id %u", task.id);
                return false;
            }
            seen_ids.push_back(task.id);
            candidate_next_id = std::max(candidate_next_id, task.id + 1);
            if (task.state != ReminderState::kCancelled) parsed.push_back(std::move(task));
        }

        tasks_ = std::move(parsed);
        next_id_ = candidate_next_id;
        return true;
    };

    std::string raw;
    bool file_not_found = false;
    const bool file_read = ReminderStorage::Read(raw, file_not_found);
    if (file_read && parse_tasks(raw)) {
        bool primary_ready = !file_not_found;
        if (file_not_found) {
            // Read() may have recovered a complete temp file after power loss. Promote
            // it before retiring any legacy NVS copy.
            primary_ready = ReminderStorage::WriteAtomically(raw);
            if (!primary_ready) {
                ESP_LOGW(TAG, "Recovered reminder temp file remains unpromoted; NVS will be preserved");
            }
        }

        // A previous boot may have completed the file migration but reset before
        // deleting the legacy NVS key. Remove only that reminder key, never the namespace.
        Settings legacy(kNvsNamespace, false);
        const std::string legacy_raw = legacy.GetString(kNvsKey);
        if (primary_ready && !legacy_raw.empty() && legacy_raw == raw) {
            Settings cleanup(kNvsNamespace, true);
            cleanup.EraseKey(kNvsKey);
            ESP_LOGI(TAG, "Restored reminders from LittleFS; legacy NVS copy matches");
        } else if (!legacy_raw.empty()) {
            // A different NVS value may have been written by an older firmware after
            // rollback. Preserve it rather than silently deleting a potentially newer copy.
            ESP_LOGW(TAG, "LittleFS and legacy NVS reminder data differ or file recovery is pending; preserving NVS copy");
        }
        ESP_LOGI(TAG, "Restored reminders from LittleFS");
        return true;
    }

    if (file_read) {
        ESP_LOGE(TAG, "LittleFS reminder file is invalid; trying the preserved NVS copy");
    } else if (ReminderStorage::IsReady() && !file_not_found) {
        ESP_LOGE(TAG, "LittleFS reminder file could not be read; trying the preserved NVS copy");
    }

    Settings legacy(kNvsNamespace, false);
    const std::string legacy_raw = legacy.GetString(kNvsKey);
    if (legacy_raw.empty()) {
        // No legacy data is a normal first boot. A non-empty but unreadable primary
        // file is not treated as an empty reminder list.
        return !file_read && (file_not_found || !ReminderStorage::IsReady());
    }
    if (!parse_tasks(legacy_raw)) {
        ESP_LOGE(TAG, "Legacy NVS reminder data is invalid; preserving it for recovery");
        return false;
    }

    if (ReminderStorage::IsReady() && file_not_found) {
        // Keep the NVS source until the LittleFS copy has been written and read back.
        if (ReminderStorage::WriteAtomically(legacy_raw)) {
            std::string verified;
            bool verified_missing = false;
            if (ReminderStorage::Read(verified, verified_missing) && verified == legacy_raw) {
                Settings cleanup(kNvsNamespace, true);
                cleanup.EraseKey(kNvsKey);
                ESP_LOGI(TAG, "Migrated legacy reminders from NVS to LittleFS");
            } else {
                ESP_LOGE(TAG, "Reminder migration read-back failed; legacy NVS data preserved");
            }
        } else {
            ESP_LOGE(TAG, "Reminder migration write failed; legacy NVS data preserved");
        }
    } else if (!ReminderStorage::IsReady()) {
        ESP_LOGW(TAG, "LittleFS unavailable; loaded legacy reminders read-only from NVS");
    }

    return true;
}

// Keep the persisted state compatible with the stable firmware: an unresolved response is
// stored as "playing", which older firmware already recovers as due after reboot. The model-facing
// task list still exposes the richer "awaiting_response" runtime state through StateName().
static const char* StoredStateName(ReminderState state) {
    return state == ReminderState::kAwaitingResponse ? "playing"
                                                      : ReminderManager::StateName(state);
}

// Serializes tasks_ to JSON. Returns false on allocation or serialization failure.
static bool BuildTasksJson(const std::vector<ReminderTask>& tasks, std::string& out) {
    CJsonUniquePtr root(cJSON_CreateObject());
    CJsonUniquePtr array(cJSON_CreateArray());
    if (root == nullptr || array == nullptr) return false;
    cJSON_AddNumberToObject(root.get(), "version", kJsonVersion);
    for (const auto& task : tasks) {
        CJsonUniquePtr item(cJSON_CreateObject());
        if (item == nullptr) return false;
        cJSON_AddNumberToObject(item.get(), "id", task.id);
        cJSON_AddStringToObject(item.get(), "text", task.text.c_str());
        cJSON_AddStringToObject(item.get(), "type", ReminderManager::TypeName(task.type));
        cJSON_AddStringToObject(item.get(), "state", StoredStateName(task.state));
        cJSON_AddStringToObject(item.get(), "action", ReminderManager::ActionName(task.action));
        if (task.action == ReminderAction::kPlayMusic) {
            cJSON_AddStringToObject(item.get(), "song_id", task.song_id.c_str());
        } else if (task.action == ReminderAction::kPlayTfMusic) {
            cJSON_AddNumberToObject(item.get(), "tf_folder", task.tf_folder);
            cJSON_AddNumberToObject(item.get(), "tf_track", task.tf_track);
        }
        cJSON_AddBoolToObject(item.get(), "recurring_active", task.recurring_active);
        cJSON_AddNumberToObject(item.get(), "trigger_ms", static_cast<double>(task.trigger_ms));
        cJSON_AddNumberToObject(item.get(), "trigger_unix", static_cast<double>(task.trigger_unix));
        cJSON_AddNumberToObject(item.get(), "created_ms", static_cast<double>(task.created_ms));
        cJSON_AddNumberToObject(item.get(), "retry_count", task.retry_count);
        cJSON_AddNumberToObject(item.get(), "last_fired_unix",
                                static_cast<double>(task.last_fired_unix));
        cJSON_AddNumberToObject(item.get(), "daily_hour", task.daily_hour);
        cJSON_AddNumberToObject(item.get(), "daily_minute", task.daily_minute);
        cJSON_AddNumberToObject(item.get(), "weekly_weekday", task.weekly_weekday);
        cJSON_AddNumberToObject(item.get(), "weekly_hour", task.weekly_hour);
        cJSON_AddNumberToObject(item.get(), "weekly_minute", task.weekly_minute);
        cJSON_AddItemToArray(array.get(), item.release());
    }
    cJSON_AddItemToObject(root.get(), "tasks", array.release());
    CJsonStringUniquePtr json(cJSON_PrintUnformatted(root.get()));
    if (json == nullptr) return false;
    out.assign(json.get());
    return true;
}

bool ReminderManager::SaveLocked() {
    std::string json;
    if (!BuildTasksJson(tasks_, json)) {
        ESP_LOGE(TAG, "Failed to persist reminders: serialization failed");
        return false;
    }
    if (!ReminderStorage::WriteAtomically(json)) {
        ESP_LOGE(TAG, "Reminder changes could not be persisted to LittleFS");
        return false;
    }
    return true;
}

void ReminderManager::Init() {
    std::lock_guard<std::mutex> lock(mutex_);
    LoadLocked();

    const uint64_t now_ms = NowMonotonicMs();
    const bool time_synced = IsSystemTimeSynced();
    const int64_t now_unix = time_synced ? NowUnixSeconds() : 0;
    bool changed = false;
    relative_restore_pending_ = false;
    for (auto& task : tasks_) {
        if (task.action == ReminderAction::kUnsupported) {
            if (task.state != ReminderState::kCompleted && task.state != ReminderState::kCancelled) {
                task.state = ReminderState::kPaused;
                changed = true;
            }
            ESP_LOGE(TAG, "Reminder %u has an unsupported action; it was paused for safety",
                     task.id);
            continue;
        }
        if (task.state == ReminderState::kPlaying ||
            task.state == ReminderState::kAwaitingResponse) {
            task.state = ReminderState::kDue;
            changed = true;
            ESP_LOGW(TAG, "Reminder %u was active at restart, marking it due", task.id);
            continue;
        }
        if (task.state != ReminderState::kPending) continue;
        if (task.type == ReminderType::kRelative) {
            if (task.trigger_unix > 0) {
                if (!time_synced) {
                    // Wi-Fi/SNTP may not be ready during Init(). Defer rebasing until the
                    // first clock tick with trusted wall time; never restart the full delay.
                    relative_restore_pending_ = true;
                    ESP_LOGI(TAG, "Reminder %u restore deferred until system time sync", task.id);
                    continue;
                }
                if (now_unix >= task.trigger_unix) {
                    const int64_t overdue_seconds = now_unix - task.trigger_unix;
                    if (overdue_seconds <= kLateGraceSeconds) {
                        task.state = ReminderState::kDue;
                        ESP_LOGI(TAG, "Relative reminder %u expired while off; it will play now",
                                 task.id);
                    } else {
                        task.state = ReminderState::kCompleted;
                        ESP_LOGW(TAG, "Relative reminder %u expired while off; marked completed",
                                 task.id);
                    }
                } else {
                    const uint64_t remaining_ms =
                        static_cast<uint64_t>(task.trigger_unix - now_unix) * 1000ULL;
                    if (remaining_ms > UINT64_MAX - now_ms) {
                        ESP_LOGE(TAG, "Relative reminder %u remaining delay overflow", task.id);
                        task.state = ReminderState::kPaused;
                    } else {
                        task.trigger_ms = now_ms + remaining_ms;
                        task.created_ms = now_ms;
                        ESP_LOGI(TAG, "Reminder %u restored with %llu ms remaining", task.id,
                                 static_cast<unsigned long long>(remaining_ms));
                    }
                }
                changed = true;
                continue;
            }

            // Legacy relative reminders have no wall-clock deadline. Preserve compatibility
            // by re-arming their original delay; newly created reminders never use this path
            // when the system clock was trusted at creation.
            const uint64_t delay_ms = task.trigger_ms > task.created_ms
                                          ? task.trigger_ms - task.created_ms
                                          : task.trigger_ms;
            task.trigger_ms = now_ms + delay_ms;
            task.created_ms = now_ms;
            changed = true;
            ESP_LOGW(TAG, "Legacy reminder %u re-armed for %llu ms after boot", task.id,
                     static_cast<unsigned long long>(delay_ms));
            continue;
        }
        bool expired = false;
        int64_t overdue_seconds = 0;
        if (time_synced && task.trigger_unix > 0) {
            expired = now_unix >= task.trigger_unix;
            if (expired) overdue_seconds = now_unix - task.trigger_unix;
        }
        if (!expired) continue;
        if (overdue_seconds <= kLateGraceSeconds) {
            task.state = ReminderState::kDue;
            changed = true;
            ESP_LOGI(TAG, "Reminder %u expired while the device was off, it will play now",
                     task.id);
            continue;
        }
        if (IsRecurring(task.type)) {
            const int64_t next = ComputeNextTrigger(task, now_unix);
            if (next > 0) {
                task.trigger_unix = next;
                task.recurring_active = true;
                changed = true;
                ESP_LOGW(TAG, "Reminder %u missed, next run scheduled", task.id);
            } else {
                task.state = ReminderState::kCancelled;
                task.recurring_active = false;
                changed = true;
                ESP_LOGE(TAG, "Reminder %u has no future occurrence, cancelled", task.id);
            }
        } else {
            task.state = ReminderState::kCompleted;
            task.recurring_active = false;
            changed = true;
            ESP_LOGW(TAG, "One-shot reminder %u expired while the device was off, marked completed",
                     task.id);
        }
    }
    if (changed && !SaveLocked()) {
        ESP_LOGE(TAG, "Failed to persist reminder state changes during initialization");
    }
    ESP_LOGI(TAG, "Loaded %u reminder task(s)", static_cast<unsigned>(tasks_.size()));
}

ReminderTask* ReminderManager::FindLocked(uint32_t id) {
    for (auto& task : tasks_) {
        if (task.id == id) return &task;
    }
    return nullptr;
}
const ReminderTask* ReminderManager::FindLocked(uint32_t id) const {
    for (const auto& task : tasks_) {
        if (task.id == id) return &task;
    }
    return nullptr;
}
size_t ReminderManager::ActiveCountLocked() const {
    size_t count = 0;
    for (const auto& task : tasks_) {
        if (task.state != ReminderState::kCompleted && task.state != ReminderState::kCancelled)
            ++count;
    }
    return count;
}

void ReminderManager::PruneFinishedLocked() {
    while (tasks_.size() >= kMaxTasks) {
        uint32_t newest_id = 0;
        for (const auto& task : tasks_) newest_id = std::max(newest_id, task.id);
        auto victim = tasks_.end();
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            const bool finished =
                it->state == ReminderState::kCompleted || it->state == ReminderState::kCancelled;
            if (finished && it->id != newest_id) {
                victim = it;
                break;
            }
        }
        if (victim == tasks_.end()) return;
        tasks_.erase(victim);
    }
}

uint32_t ReminderManager::CreateReminder(const std::string& text, ReminderType type,
                                         uint64_t delay_ms, int64_t trigger_unix,
                                         int hour, int minute, int day_offset, int year,
                                         int month, int day, int daily_hour, int daily_minute,
                                         int weekly_weekday, int weekly_hour, int weekly_minute,
                                         std::string& out_error, ReminderAction action,
                                         std::string song_id, int tf_folder, int tf_track) {
    out_error.clear();
    if (text.empty() || IsBlank(text)) {
        out_error = "empty-text";
        return 0;
    }
    if (text.size() > kMaxTextBytes) {
        out_error = "text-too-long";
        return 0;
    }
    const bool valid_speak = action == ReminderAction::kSpeak && song_id.empty() &&
                              tf_folder == 0 && tf_track == 0;
    const bool valid_network_music = action == ReminderAction::kPlayMusic &&
                                     !song_id.empty() && song_id.size() <= kMaxSongIdBytes &&
                                     tf_folder == 0 && tf_track == 0;
    const bool valid_tf_music = action == ReminderAction::kPlayTfMusic && song_id.empty() &&
                                tf_folder >= 1 && tf_folder <= 99 &&
                                tf_track >= 1 && tf_track <= 255;
    if (!valid_speak && !valid_network_music && !valid_tf_music) {
        out_error = "invalid-action";
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ActiveCountLocked() >= kMaxTasks) {
        out_error = "task-limit-reached";
        return 0;
    }
    ReminderTask task;
    task.text = text;
    task.state = ReminderState::kPending;
    task.action = action;
    task.song_id = std::move(song_id);
    task.tf_folder = tf_folder;
    task.tf_track = tf_track;
    task.created_ms = NowMonotonicMs();
    task.last_fired_unix = 0;
    out_error = BuildSchedule(type, delay_ms, trigger_unix, hour, minute, day_offset, year, month,
                              day, daily_hour, daily_minute, weekly_weekday, weekly_hour,
                              weekly_minute, task.created_ms, task);
    if (!out_error.empty()) return 0;

    const std::vector<ReminderTask> original_tasks = tasks_;
    PruneFinishedLocked();
    task.id = next_id_++;
    if (next_id_ == 0) next_id_ = 1;
    const uint32_t id = task.id;
    tasks_.push_back(task);
    if (!SaveLocked()) {
        tasks_ = original_tasks;
        next_id_ = id;
        out_error = "storage-full";
        ESP_LOGE(TAG, "Failed to persist reminder %u: storage full", id);
        return 0;
    }
    ESP_LOGI(TAG, "Created reminder %u (%s): %s", id, TypeName(type), text.c_str());
    return id;
}

bool ReminderManager::UpdateReminder(uint32_t id, const std::string& text, int hour, int minute,
                                     int day_offset, int year, int month, int day,
                                     int delay_seconds, int trigger_unix,
                                     std::string& out_error) {
    out_error.clear();
    if (!text.empty() && IsBlank(text)) {
        out_error = "empty-text";
        return false;
    }
    if (text.size() > kMaxTextBytes) {
        out_error = "text-too-long";
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr || task->state == ReminderState::kCancelled) {
        out_error = "not-found";
        return false;
    }

    const bool has_hour = hour >= 0;
    const bool has_minute = minute >= 0;
    const bool has_day_offset = day_offset >= 0;
    const bool has_year = year > 0;
    const bool has_month = month > 0;
    const bool has_day = day > 0;
    const bool has_date_part = has_year || has_month || has_day;
    const bool has_delay = delay_seconds > 0;
    const bool has_trigger = trigger_unix > 0;
    const bool has_schedule_change = has_hour || has_minute || has_day_offset ||
                                     has_date_part || has_delay || has_trigger;

    if (text.empty() && !has_schedule_change) {
        out_error = "at-least-one-field-required";
        return false;
    }
    if (has_trigger && (has_hour || has_minute || has_day_offset || has_date_part || has_delay)) {
        out_error = "invalid-time";
        return false;
    }
    if (has_day_offset && has_date_part) {
        out_error = "date-and-day-offset-conflict";
        return false;
    }
    if (has_delay && (has_hour || has_minute || has_day_offset || has_date_part || has_trigger)) {
        out_error = "invalid-time";
        return false;
    }

    // Work on a copy: every validation failure leaves the stored task untouched.
    ReminderTask updated = *task;
    if (!text.empty()) updated.text = text;

    if (has_schedule_change) {
        switch (updated.type) {
            case ReminderType::kRelative: {
                if (!has_delay || has_hour || has_minute || has_day_offset ||
                    has_date_part || has_trigger) {
                    out_error = "delay-seconds-required-for-relative";
                    return false;
                }
                const uint64_t now_ms = NowMonotonicMs();
                const uint64_t delay_ms = static_cast<uint64_t>(delay_seconds) * 1000;
                if (delay_ms == 0 || delay_ms > UINT64_MAX - now_ms) {
                    out_error = "invalid-time";
                    return false;
                }
                updated.created_ms = now_ms;
                updated.trigger_ms = now_ms + delay_ms;
                updated.trigger_unix = 0;
                if (IsSystemTimeSynced()) {
                    const int64_t now_unix = NowUnixSeconds();
                    if (now_unix <= 0 || delay_seconds > INT64_MAX - now_unix) {
                        out_error = "invalid-time";
                        return false;
                    }
                    updated.trigger_unix = now_unix + delay_seconds;
                }
                break;
            }
            case ReminderType::kAbsolute: {
                if (has_delay) {
                    out_error = "invalid-time";
                    return false;
                }
                if (!IsSystemTimeSynced()) {
                    out_error = "time-not-synced";
                    return false;
                }
                if (has_trigger) {
                    if (static_cast<int64_t>(trigger_unix) <= NowUnixSeconds()) {
                        out_error = "time-in-past";
                        return false;
                    }
                    updated.trigger_unix = trigger_unix;
                    break;
                }

                const std::time_t base_unix = static_cast<std::time_t>(updated.trigger_unix);
                struct tm target = {};
                if (updated.trigger_unix <= 0 || localtime_r(&base_unix, &target) == nullptr) {
                    out_error = "invalid-time";
                    return false;
                }
                const int target_hour = has_hour ? hour : target.tm_hour;
                const int target_minute = has_minute ? minute : target.tm_min;
                const int target_year = has_year ? year : target.tm_year + 1900;
                const int target_month = has_month ? month : target.tm_mon + 1;
                const int target_day = has_day ? day : target.tm_mday;
                if (target_hour < 0 || target_hour > 23 ||
                    target_minute < 0 || target_minute > 59 ||
                    target_year < 2025 || target_year > 2100 ||
                    target_month < 1 || target_month > 12 ||
                    target_day < 1 || target_day > 31) {
                    out_error = "invalid-date";
                    return false;
                }

                // day_offset is relative to today, retaining the existing local clock time
                // unless the caller supplied a replacement hour and/or minute.
                if (has_day_offset) {
                    const std::time_t now = static_cast<std::time_t>(NowUnixSeconds());
                    if (localtime_r(&now, &target) == nullptr) {
                        out_error = "invalid-time";
                        return false;
                    }
                    target.tm_mday += day_offset;
                } else {
                    target.tm_year = target_year - 1900;
                    target.tm_mon = target_month - 1;
                    target.tm_mday = target_day;
                }
                target.tm_hour = target_hour;
                target.tm_min = target_minute;
                target.tm_sec = 0;
                target.tm_isdst = -1;
                std::time_t candidate = mktime(&target);
                if (candidate == static_cast<std::time_t>(-1)) {
                    out_error = "invalid-time";
                    return false;
                }
                struct tm check = {};
                if (localtime_r(&candidate, &check) == nullptr ||
                    check.tm_year != target.tm_year || check.tm_mon != target.tm_mon ||
                    check.tm_mday != target.tm_mday || check.tm_hour != target_hour ||
                    check.tm_min != target_minute || check.tm_sec != 0) {
                    out_error = "invalid-date";
                    return false;
                }
                const int64_t now_unix = NowUnixSeconds();
                if (static_cast<int64_t>(candidate) <= now_unix) {
                    if (has_day_offset && day_offset == 0) {
                        struct tm tomorrow = check;
                        tomorrow.tm_mday += 1;
                        tomorrow.tm_isdst = -1;
                        candidate = mktime(&tomorrow);
                        if (candidate == static_cast<std::time_t>(-1) ||
                            localtime_r(&candidate, &check) == nullptr ||
                            check.tm_hour != target_hour || check.tm_min != target_minute) {
                            out_error = "invalid-time";
                            return false;
                        }
                    } else {
                        out_error = "time-in-past";
                        return false;
                    }
                }
                if (static_cast<int64_t>(candidate) <= now_unix) {
                    out_error = "time-in-past";
                    return false;
                }
                updated.trigger_unix = static_cast<int64_t>(candidate);
                break;
            }
            case ReminderType::kDaily:
            case ReminderType::kWeekly:
                out_error = "time-update-not-supported-for-recurring";
                return false;
        }
    }

    updated.state = ReminderState::kPending;
    updated.retry_not_before_ms = 0;
    updated.retry_count = 0;
    const ReminderTask original = *task;
    *task = updated;
    if (!SaveLocked()) {
        // Save failure must restore the in-memory task because persistence is transactional.
        if (ReminderTask* current = FindLocked(id)) *current = original;
        out_error = "storage-full";
        ESP_LOGE(TAG, "Failed to persist update of reminder %u: storage full", id);
        return false;
    }
    ESP_LOGI(TAG, "Updated reminder %u (%s): %s", id, TypeName(updated.type),
             updated.text.c_str());
    return true;
}

bool ReminderManager::CancelReminder(uint32_t id, std::string& out_error) {
    out_error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr || task->state == ReminderState::kCancelled) {
        out_error = "not-found";
        return false;
    }
    std::vector<ReminderTask> original_tasks = tasks_;
    task->state = ReminderState::kCancelled;
    task->recurring_active = false;
    if (!SaveLocked()) {
        // SaveLocked may prune entries and invalidate task pointers.
        tasks_.swap(original_tasks);
        out_error = "storage-full";
        ESP_LOGE(TAG, "Failed to persist cancellation of reminder %u: storage full", id);
        return false;
    }
    ESP_LOGI(TAG, "Cancelled reminder %u", id);
    return true;
}

bool ReminderManager::CancelAll(std::string& out_error) {
    out_error.clear();
    std::lock_guard<std::mutex> lock(mutex_);
    if (tasks_.empty()) {
        return true;
    }
    std::vector<ReminderTask> original_tasks = tasks_;
    bool changed = false;
    for (auto& task : tasks_) {
        if (task.state == ReminderState::kCancelled) continue;
        task.state = ReminderState::kCancelled;
        task.recurring_active = false;
        changed = true;
    }
    if (!changed) {
        return true;
    }
    if (!SaveLocked()) {
        tasks_.swap(original_tasks);
        out_error = "storage-full";
        ESP_LOGE(TAG, "Failed to persist cancellation of all reminders: storage full");
        return false;
    }
    ESP_LOGI(TAG, "Cancelled all reminders");
    return true;
}

std::vector<ReminderTask> ReminderManager::ListReminders(bool include_completed) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ReminderTask> result;
    result.reserve(tasks_.size());
    for (const auto& task : tasks_) {
        if (task.state == ReminderState::kCancelled) continue;
        if (!include_completed && task.state == ReminderState::kCompleted) continue;
        result.push_back(task);
    }
    std::sort(result.begin(), result.end(),
              [](const ReminderTask& lhs, const ReminderTask& rhs) { return lhs.id < rhs.id; });
    return result;
}

size_t ReminderManager::MarkDueTasks() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (tasks_.empty()) return 0;
    const auto original_tasks = tasks_;
    const uint64_t now_ms = NowMonotonicMs();
    int64_t now_unix = NowUnixSeconds();
    if (now_unix <= kMinTrustedUnix) now_unix = 0;
    size_t marked = 0;
    bool changed = false;

    // Init can run before Wi-Fi/SNTP is available. Rebase persisted relative reminders
    // exactly once when trusted wall time first becomes available.
    bool restore_completed = false;
    if (relative_restore_pending_ && now_unix > 0) {
        for (auto& task : tasks_) {
            if (task.type != ReminderType::kRelative || task.state != ReminderState::kPending ||
                task.trigger_unix <= 0) continue;
            if (now_unix >= task.trigger_unix) {
                const int64_t overdue_seconds = now_unix - task.trigger_unix;
                if (overdue_seconds <= kLateGraceSeconds) {
                    task.state = ReminderState::kDue;
                    ++marked;
                    ESP_LOGI(TAG, "Relative reminder %u expired during reboot; marking due", task.id);
                } else {
                    task.state = ReminderState::kCompleted;
                    ESP_LOGW(TAG, "Relative reminder %u expired during reboot; marking completed",
                             task.id);
                }
            } else {
                const uint64_t remaining_ms =
                    static_cast<uint64_t>(task.trigger_unix - now_unix) * 1000ULL;
                if (remaining_ms > UINT64_MAX - now_ms) {
                    task.state = ReminderState::kPaused;
                    ESP_LOGE(TAG, "Relative reminder %u remaining delay overflow; paused", task.id);
                } else {
                    task.trigger_ms = now_ms + remaining_ms;
                    task.created_ms = now_ms;
                    ESP_LOGI(TAG, "Reminder %u restored after time sync with %llu ms remaining",
                             task.id, static_cast<unsigned long long>(remaining_ms));
                }
            }
            changed = true;
        }
        restore_completed = true;
    }

    for (auto& task : tasks_) {
        if (task.state != ReminderState::kPending) continue;
        bool due = false;
        if (task.type == ReminderType::kRelative) {
            if (relative_restore_pending_ && now_unix == 0 && task.trigger_unix > 0) continue;
            due = now_ms >= task.trigger_ms;
        } else if (now_unix > 0 && task.trigger_unix > 0) {
            due = now_unix >= task.trigger_unix;
        }
        if (!due) continue;
        task.state = ReminderState::kDue;
        if (!IsRecurring(task.type)) task.recurring_active = false;
        ++marked;
        changed = true;
        ESP_LOGI(TAG, "Reminder %u is due", task.id);
    }
    if (changed && !SaveLocked()) {
        tasks_ = original_tasks;
        ESP_LOGE(TAG, "Failed to persist reminder state/deadline changes; restored in-memory state");
        return 0;
    }
    if (restore_completed) relative_restore_pending_ = false;
    return marked;
}

bool ReminderManager::TakeNextDueTask(ReminderTask& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    // An unresolved reminder owns the response channel; never start another reminder beside it.
    for (const auto& task : tasks_) {
        if (task.state == ReminderState::kAwaitingResponse) return false;
    }
    const uint64_t now_ms = NowMonotonicMs();
    const ReminderTask* next = nullptr;
    for (const auto& task : tasks_) {
        if (task.state != ReminderState::kDue || task.retry_not_before_ms > now_ms) continue;
        if (next == nullptr || task.id < next->id) next = &task;
    }
    if (next == nullptr) return false;
    out = *next;
    return true;
}

bool ReminderManager::TakeDueMusicFollowup(ReminderTask& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now_ms = NowMonotonicMs();
    const ReminderTask* spoken = nullptr;
    for (const auto& task : tasks_) {
        if (task.state == ReminderState::kAwaitingResponse &&
            task.action == ReminderAction::kSpeak) {
            spoken = &task;
            break;
        }
    }
    if (spoken == nullptr) return false;

    ReminderTask* music = nullptr;
    for (auto& candidate : tasks_) {
        const uint64_t created_delta = candidate.created_ms > spoken->created_ms
            ? candidate.created_ms - spoken->created_ms
            : spoken->created_ms - candidate.created_ms;
        if (candidate.state != ReminderState::kDue ||
            candidate.action != ReminderAction::kPlayMusic ||
            candidate.retry_not_before_ms > now_ms ||
            candidate.type != spoken->type || created_delta > 60000) {
            continue;
        }

        bool same_schedule = false;
        switch (spoken->type) {
            case ReminderType::kRelative: {
                const uint64_t a = candidate.trigger_ms;
                const uint64_t b = spoken->trigger_ms;
                same_schedule = a > b ? a - b <= 10000 : b - a <= 10000;
                break;
            }
            case ReminderType::kAbsolute:
                same_schedule = candidate.trigger_unix == spoken->trigger_unix;
                break;
            case ReminderType::kDaily:
                same_schedule = candidate.daily_hour == spoken->daily_hour &&
                                candidate.daily_minute == spoken->daily_minute;
                break;
            case ReminderType::kWeekly:
                same_schedule = candidate.weekly_weekday == spoken->weekly_weekday &&
                                candidate.weekly_hour == spoken->weekly_hour &&
                                candidate.weekly_minute == spoken->weekly_minute;
                break;
        }
        if (same_schedule && (music == nullptr || candidate.id < music->id)) {
            music = &candidate;
        }
    }
    if (music == nullptr) return false;

    music->state = ReminderState::kPlaying;
    music->retry_not_before_ms = 0;
    const int64_t now_unix = NowUnixSeconds();
    if (now_unix > kMinTrustedUnix) music->last_fired_unix = now_unix;
    if (!SaveLocked()) {
        ESP_LOGE(TAG, "Failed to persist paired music reminder %u as playing; runtime state retained",
                 music->id);
    }
    out = *music;
    ESP_LOGI(TAG, "Claimed music follow-up %u for spoken reminder %u",
             music->id, spoken->id);
    return true;
}

void ReminderManager::MarkPlaying(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr) {
        ESP_LOGW(TAG, "Reminder %u no longer exists, cannot start playing it", id);
        return;
    }
    if (task->state != ReminderState::kDue) {
        ESP_LOGW(TAG, "Reminder %u is %s, not starting it", id, StateName(task->state));
        return;
    }
    task->state = ReminderState::kPlaying;
    task->retry_not_before_ms = 0;
    const int64_t now_unix = NowUnixSeconds();
    if (now_unix > kMinTrustedUnix) task->last_fired_unix = now_unix;
    if (!SaveLocked()) {
        // Playback is about to proceed; keep the runtime state transition so its
        // completion callback can still resolve the reminder in this boot.
        ESP_LOGE(TAG, "Failed to persist playing state for reminder %u; runtime state retained", id);
    }
    ESP_LOGI(TAG, "Reminder %u is playing", id);
}

void ReminderManager::MarkPlaybackFailed(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr) {
        ESP_LOGW(TAG, "Reminder %u no longer exists, nothing to roll back", id);
        return;
    }
    if (task->state != ReminderState::kPlaying) {
        ESP_LOGW(TAG, "Reminder %u is %s, nothing to roll back", id, StateName(task->state));
        return;
    }
    task->state = ReminderState::kDue;
    if (!SaveLocked()) {
        ESP_LOGE(TAG, "Failed to persist due state after playback failure for reminder %u; runtime state retained", id);
    }
    ESP_LOGW(TAG, "Reminder %u could not be played, it stays due", id);
}

void ReminderManager::OnPlaybackFinished(uint32_t id, PcmTtsPlayer::Error error) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr) {
        ESP_LOGW(TAG, "Reminder %u no longer exists, ignoring the playback result", id);
        return;
    }
    if (task->state != ReminderState::kPlaying) {
        ESP_LOGW(TAG, "Reminder %u is %s, ignoring the playback result", id,
                 StateName(task->state));
        return;
    }
    if (error == PcmTtsPlayer::Error::kSuccess) {
        task->state = ReminderState::kAwaitingResponse;
        ESP_LOGI(TAG, "Reminder %u playback finished; awaiting user response", id);
    } else if (error == PcmTtsPlayer::Error::kCancelled) {
        if (IsRecurring(task->type)) {
            task->state = ReminderState::kPending;
            task->recurring_active = true;
        } else {
            task->state = ReminderState::kDue;
        }
        ESP_LOGW(TAG, "Reminder %u was interrupted before it finished, it stays active", id);
    } else {
        task->state = ReminderState::kDue;
        ESP_LOGW(TAG, "Reminder %u playback failed (%s), it stays due", id,
                 PcmTtsPlayer::GetErrorName(error));
    }
    if (!SaveLocked()) {
        // Audio has already finished; preserve the runtime result so the response
        // path remains usable. A reboot will recover from the last durable state.
        ESP_LOGE(TAG, "Failed to persist playback result for reminder %u; runtime state retained", id);
    }
}

bool ReminderManager::CompleteAutomaticAction(uint32_t id, std::string& out_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr) {
        out_error = "not-found";
        return false;
    }
    if (task->state != ReminderState::kPlaying ||
        (task->action != ReminderAction::kPlayMusic &&
         task->action != ReminderAction::kPlayTfMusic)) {
        out_error = "invalid-state";
        return false;
    }

    if (IsRecurring(task->type) && !IsSystemTimeSynced()) {
        out_error = "time-not-synced";
        return false;
    }
    if (IsRecurring(task->type)) {
        const int64_t after = std::max(task->last_fired_unix, NowUnixSeconds());
        const int64_t next = ComputeNextTrigger(*task, after);
        if (next > 0) {
            task->trigger_unix = next;
            task->state = ReminderState::kPending;
            task->recurring_active = true;
        } else {
            task->state = ReminderState::kCompleted;
            task->recurring_active = false;
            ESP_LOGW(TAG, "Reminder %u completed; no next recurring run could be calculated", id);
        }
    } else {
        task->state = ReminderState::kCompleted;
        task->recurring_active = false;
    }
    task->retry_count = 0;
    task->retry_not_before_ms = 0;
    if (!SaveLocked()) {
        // The music action has already started. Keep the runtime transition so it cannot
        // fire again in this boot; the durable kPlaying state will be re-armed after reboot.
        ESP_LOGE(TAG, "Music reminder %u started but its completion state could not be persisted", id);
        out_error = "storage-full";
        return false;
    }
    ESP_LOGI(TAG, "Automatic music reminder %u completed", id);
    out_error.clear();
    return true;
}

bool ReminderManager::GetAwaitingResponseTask(ReminderTask& out) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& task : tasks_) {
        if (task.state == ReminderState::kAwaitingResponse) {
            out = task;
            return true;
        }
    }
    return false;
}

bool ReminderManager::ResolveReminderResponse(uint32_t id, bool completed, uint64_t delay_ms,
                                                std::string& out_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr) {
        out_error = "reminder id not found";
        return false;
    }
    const bool awaiting_response = task->state == ReminderState::kAwaitingResponse;
    const bool paused = task->state == ReminderState::kPaused;
    const bool not_yet_spoken = task->state == ReminderState::kPending ||
                                task->state == ReminderState::kDue;

    // Completion may acknowledge any active task, including one not spoken yet. Snoozing only
    // makes sense after the reminder has been spoken and is awaiting the user's decision.
    if (completed) {
        if (!awaiting_response && !paused && !not_yet_spoken) {
            out_error = "reminder cannot be completed in its current state";
            return false;
        }
    } else if (!awaiting_response && !paused) {
        out_error = "only an awaiting-response or paused reminder can be snoozed";
        return false;
    }
    if (awaiting_response) {
        for (const auto& candidate : tasks_) {
            if (candidate.id != id && candidate.state == ReminderState::kAwaitingResponse) {
                out_error = "another reminder currently owns the response channel";
                return false;
            }
        }
    }

    if (!completed) {
        const ReminderTask original = *task;
        const uint64_t now = NowMonotonicMs();
        if (delay_ms == 0 || delay_ms > UINT64_MAX - now) {
            out_error = "invalid snooze delay";
            return false;
        }
        task->state = ReminderState::kDue;
        task->retry_not_before_ms = now + delay_ms;
        task->retry_count = 0;
        ESP_LOGI(TAG, "Reminder %u snoozed by user", task->id);
        if (!SaveLocked()) {
            if (ReminderTask* current = FindLocked(id)) *current = original;
            out_error = "storage-full";
            return false;
        }
    } else if (IsRecurring(task->type)) {
        const ReminderTask original = *task;
        const int64_t after = std::max(task->last_fired_unix, NowUnixSeconds());
        const int64_t next = ComputeNextTrigger(*task, after);
        if (next > 0) {
            task->trigger_unix = next;
            task->state = ReminderState::kPending;
            task->recurring_active = true;
            task->retry_count = 0;
            task->retry_not_before_ms = 0;
            ESP_LOGI(TAG, "Reminder %u confirmed; next recurring run scheduled", task->id);
            if (!SaveLocked()) {
                if (ReminderTask* current = FindLocked(id)) *current = original;
                out_error = "storage-full";
                return false;
            }
        } else {
            const ReminderTask original = *task;
            task->state = ReminderState::kCompleted;
            task->recurring_active = false;
            task->retry_count = 0;
            task->retry_not_before_ms = 0;
            ESP_LOGW(TAG, "Reminder %u completed; no next recurring run could be calculated", id);
            if (!SaveLocked()) {
                if (ReminderTask* current = FindLocked(id)) *current = original;
                out_error = "storage-full";
                return false;
            }
        }
    } else {
        const ReminderTask original = *task;
        task->state = ReminderState::kCompleted;
        task->recurring_active = false;
        task->retry_count = 0;
        task->retry_not_before_ms = 0;
        ESP_LOGI(TAG, "Reminder %u explicitly completed and retained in history", id);
        if (!SaveLocked()) {
            if (ReminderTask* current = FindLocked(id)) *current = original;
            out_error = "storage-full";
            return false;
        }
    }
    out_error.clear();
    return true;
}

bool ReminderManager::RetryAwaitingResponse(uint32_t id, uint64_t delay_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr || task->state != ReminderState::kAwaitingResponse) return false;
    if (task->retry_count >= 2) {
        const ReminderTask original = *task;
        task->state = ReminderState::kPaused;
        task->retry_not_before_ms = 0;
        if (!SaveLocked()) {
            if (ReminderTask* current = FindLocked(id)) *current = original;
            return false;
        }
        ESP_LOGW(TAG, "Reminder %u paused after two automatic retries", id);
        return false;
    }
    const uint64_t now = NowMonotonicMs();
    if (delay_ms > UINT64_MAX - now) return false;
    const ReminderTask original = *task;
    ++task->retry_count;
    task->state = ReminderState::kDue;
    task->retry_not_before_ms = now + delay_ms;
    const uint8_t retry_count = task->retry_count;
    if (!SaveLocked()) {
        if (ReminderTask* current = FindLocked(id)) *current = original;
        return false;
    }
    ESP_LOGI(TAG, "Reminder %u response timed out; retry %u scheduled", id,
             static_cast<unsigned>(retry_count));
    return true;
}

bool ReminderManager::PauseReminder(uint32_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr || task->state != ReminderState::kAwaitingResponse) return false;
    const ReminderTask original = *task;
    task->state = ReminderState::kPaused;
    if (!SaveLocked()) {
        if (ReminderTask* current = FindLocked(id)) *current = original;
        return false;
    }
    return true;
}

bool ReminderManager::DeferAwaitingResponse(uint32_t id, uint64_t delay_ms) {
    std::lock_guard<std::mutex> lock(mutex_);
    ReminderTask* task = FindLocked(id);
    if (task == nullptr || task->state != ReminderState::kAwaitingResponse) return false;
    const uint64_t now = NowMonotonicMs();
    if (delay_ms > UINT64_MAX - now) return false;
    const ReminderTask original = *task;
    task->state = ReminderState::kDue;
    task->retry_not_before_ms = now + delay_ms;
    if (!SaveLocked()) {
        if (ReminderTask* current = FindLocked(id)) *current = original;
        return false;
    }
    ESP_LOGW(TAG, "Reminder %u deferred after response-listening failure", id);
    return true;
}

