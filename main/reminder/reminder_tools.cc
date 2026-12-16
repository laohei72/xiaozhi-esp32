#include "reminder_tools.h"

#include <esp_log.h>
#include <esp_timer.h>

#include <cJSON.h>

#include <cstdint>
#include <ctime>
#include <limits>
#include <string>

#include "cjson_utils.h"
#include "mcp_server.h"
#include "reminder_manager.h"

#define TAG "Reminder"

namespace {

// Same limit as ReminderManager: the text is sent to the TTS service unchanged, so 120 bytes is
// about 40 Chinese characters or 120 Latin ones.
constexpr int kMaxTextBytes = 120;
// ReminderManager refuses to trust the wall clock before 2025-01-01 UTC, because the device time is
// received over the network and reads 1970 until then.
constexpr int64_t kMinTrustedUnix = 1735689600;
// Room for "YYYY-MM-DD HH:MM:SS".
constexpr size_t kLocalTimeBufferSize = 24;

uint64_t NowMonotonicMs() { return static_cast<uint64_t>(esp_timer_get_time()) / 1000; }

// The wall clock, or 0 when the device has not received the network time yet.
int64_t TrustedNowUnix() {
    const std::time_t now = std::time(nullptr);
    const int64_t now_unix = static_cast<int64_t>(now);
    return now_unix > kMinTrustedUnix ? now_unix : 0;
}

// Always the device's local time: Application applies the TZ of the "reminder" NVS namespace at
// boot, so the daily/weekly schedules and this string agree.
bool FormatLocalTime(int64_t unix_seconds, char* buffer, size_t size) {
    const std::time_t seconds = static_cast<std::time_t>(unix_seconds);
    std::tm local{};
    if (localtime_r(&seconds, &local) == nullptr) {
        return false;
    }
    return std::strftime(buffer, size, "%Y-%m-%d %H:%M:%S", &local) > 0;
}

// ReminderManager reports failures as short codes; these are the sentences the model gets to read.
std::string ErrorText(const std::string& code) {
    if (code == "empty-text") {
        return "the reminder text is empty";
    }
    if (code == "text-too-long") {
        return "the reminder text is longer than 120 bytes";
    }
    if (code == "task-limit-reached") {
        return "the device already holds 16 active reminders, cancel one first";
    }
    if (code == "storage-full") {
        return "reminder storage is unavailable or full; the requested operation was not saved. The reminder was not created, modified, or cancelled.";
    }
    if (code == "invalid-action") {
        return "the reminder action is invalid; use action=speak, action=play_music with song_id, or action=play_tf_music with folder and track.";
    }
    if (code == "time-not-synced") {
        return "the device clock is not synchronized yet, so only relative reminders work";
    }
    if (code == "invalid-time") return "the requested time is not valid";
    if (code == "time-in-past") return "the explicitly requested date and time have already passed; ask the user what future time they want, and do not move it to tomorrow automatically";
    if (code == "invalid-date") return "the requested calendar date is invalid; tell the user and ask for a valid date";
    if (code == "hour-minute-required" || code == "hour-minute-must-be-paired") return "hour and minute must both be provided";
    if (code == "at-least-one-field-required") return "provide at least one field to change";
    if (code == "date-must-be-complete") return "year, month and day must be provided together";
    if (code == "delay-seconds-required-for-relative") return "delay_seconds is required for a relative reminder";
    if (code == "time-update-not-supported-for-recurring") return "schedule changes for daily and weekly reminders are not supported; only text can be changed";
    if (code == "date-and-day-offset-conflict") return "use either year/month/day or day_offset, not both";
    if (code == "not-found") {
        return "no reminder with that id";
    }
    return code.empty() ? std::string("the reminder could not be saved") : code;
}

bool ParseType(const std::string& name, ReminderType& type) {
    if (name == "relative") {
        type = ReminderType::kRelative;
        return true;
    }
    if (name == "absolute") {
        type = ReminderType::kAbsolute;
        return true;
    }
    if (name == "daily") {
        type = ReminderType::kDaily;
        return true;
    }
    if (name == "weekly") {
        type = ReminderType::kWeekly;
        return true;
    }
    return false;
}

// Tool arguments mapped to the slots ReminderManager::CreateReminder()/UpdateReminder() expect.
struct Schedule {
    ReminderType type = ReminderType::kRelative;
    uint64_t delay_ms = 0;
    int64_t trigger_unix = 0;
    int hour = -1;
    int minute = -1;
    int day_offset = -1;
    int year = 0;
    int month = 0;
    int day = 0;
    int daily_hour = 0;
    int daily_minute = 0;
    int weekly_weekday = 0;
    int weekly_hour = 0;
    int weekly_minute = 0;
};

// Returns an empty string on success, otherwise the message to answer the model with. The schema
// stays flat on purpose: hour/minute mean the daily rule or the weekly rule depending on |type|, so
// the model never has to nest objects.
std::string BuildScheduleFromProperties(const PropertyList& properties, Schedule& schedule) {
    if (!ParseType(properties["type"].value<std::string>(), schedule.type)) {
        return "type must be one of: relative, absolute, daily, weekly";
    }
    const int delay_seconds = properties["delay_seconds"].value<int>();
    const int trigger_unix = properties["trigger_unix"].value<int>();
    const int hour = properties["hour"].value<int>();
    const int minute = properties["minute"].value<int>();
    const int day_offset = properties["day_offset"].value<int>();
    const int year = properties["year"].value<int>();
    const int month = properties["month"].value<int>();
    const int day = properties["day"].value<int>();
    const int weekday = properties["weekday"].value<int>();

    switch (schedule.type) {
        case ReminderType::kRelative:
            if (delay_seconds <= 0) {
                return "delay_seconds must be greater than 0 for a relative reminder";
            }
            schedule.delay_ms = static_cast<uint64_t>(delay_seconds) * 1000;
            break;
        case ReminderType::kAbsolute: {
            const bool has_hour = hour >= 0, has_minute = minute >= 0;
            if (has_hour != has_minute) return "hour-minute-required";
            const bool any_date = year != 0 || month != 0 || day != 0;
            const bool has_date = year > 0 && month > 0 && day > 0;
            if (any_date && !has_date) return "invalid-date";
            if (has_date && day_offset >= 0) return "date-and-day-offset-conflict";
            if (has_date && !has_hour) return "hour-minute-required";
            if (!has_hour && trigger_unix <= 0) return "invalid-time";
            schedule.trigger_unix = trigger_unix;
            schedule.hour = hour; schedule.minute = minute; schedule.day_offset = day_offset;
            schedule.year = year; schedule.month = month; schedule.day = day;
            break;
        }
        case ReminderType::kDaily:
            schedule.daily_hour = hour;
            schedule.daily_minute = minute;
            break;
        case ReminderType::kWeekly:
            schedule.weekly_weekday = weekday;
            schedule.weekly_hour = hour;
            schedule.weekly_minute = minute;
            break;
    }
    return "";
}

// One task as the model sees it. |now_unix| is 0 when the clock is not synchronized; |now_ms| is
// the monotonic clock relative reminders are measured against.
cJSON* TaskToJson(const ReminderTask& task, int64_t now_unix, uint64_t now_ms) {
    cJSON* item = cJSON_CreateObject();
    if (item == nullptr) {
        return nullptr;
    }
    cJSON_AddNumberToObject(item, "id", task.id);
    cJSON_AddStringToObject(item, "text", task.text.c_str());
    cJSON_AddStringToObject(item, "type", ReminderManager::TypeName(task.type));
    cJSON_AddStringToObject(item, "action", ReminderManager::ActionName(task.action));
    if (task.action == ReminderAction::kPlayMusic) {
        cJSON_AddStringToObject(item, "song_id", task.song_id.c_str());
    } else if (task.action == ReminderAction::kPlayTfMusic) {
        cJSON_AddNumberToObject(item, "folder", task.tf_folder);
        cJSON_AddNumberToObject(item, "track", task.tf_track);
    }
    cJSON_AddStringToObject(item, "state", ReminderManager::StateName(task.state));
    // Explain the operational meaning of each state to the model. In particular, "due" means
    // the trigger time has passed but the reminder has not been spoken yet; playback waits for
    // the device to become idle.
    const char* state_description = "";
    switch (task.state) {
        case ReminderState::kPending:
            state_description = "Scheduled; waiting for its trigger time.";
            break;
        case ReminderState::kDue:
            state_description = "The trigger time has passed, but the reminder has NOT been spoken yet; it is waiting for the device to become idle so playback can start.";
            break;
        case ReminderState::kPlaying:
            state_description = (task.action == ReminderAction::kPlayMusic ||
                                  task.action == ReminderAction::kPlayTfMusic)
                ? "The reminder is being announced; its selected music track will start automatically after the second announcement."
                : "The reminder is currently being spoken.";
            break;
        case ReminderState::kAwaitingResponse:
            state_description = "The reminder has been spoken and is waiting for the user's response.";
            break;
        case ReminderState::kPaused:
            state_description = task.action == ReminderAction::kUnsupported
                ? "This reminder uses an unsupported action on this firmware. It was safely paused and will not execute."
                : "The response session ended before the reminder was resolved; it is paused and waiting for the user to handle it.";
            break;
        case ReminderState::kCompleted:
            state_description = "The reminder has been completed.";
            break;
        case ReminderState::kCancelled:
            state_description = "The reminder has been cancelled.";
            break;
    }
    cJSON_AddStringToObject(item, "state_description", state_description);

    // Short Chinese labels make the state immediately understandable to the voice model.
    const char* state_text = "";
    switch (task.state) {
        case ReminderState::kPending:
            state_text = "未到期，等待提醒时间";
            break;
        case ReminderState::kDue:
            state_text = "已到期，但尚未播报，等待设备空闲后播放";
            break;
        case ReminderState::kPlaying:
            state_text = (task.action == ReminderAction::kPlayMusic ||
                           task.action == ReminderAction::kPlayTfMusic)
                ? "正在播报，随后自动启动指定歌曲"
                : "正在播报";
            break;
        case ReminderState::kAwaitingResponse:
            state_text = "已经播报，正在等待用户回应确认";
            break;
        case ReminderState::kPaused:
            state_text = task.action == ReminderAction::kUnsupported
                ? "提醒动作暂不支持，已安全暂停"
                : "已经播报，但回应会话已结束，暂停等待用户处理";
            break;
        case ReminderState::kCompleted:
            state_text = "已完成";
            break;
        case ReminderState::kCancelled:
            state_text = "已取消";
            break;
    }
    cJSON_AddStringToObject(item, "state_text", state_text);

    int64_t next_unix = 0;
    if (task.type == ReminderType::kRelative) {
        // Prefer the persisted wall-clock deadline so listings remain correct across reboot.
        if (task.trigger_unix > 0) {
            if (now_unix > 0) {
                const int64_t remaining_seconds =
                    task.trigger_unix > now_unix ? task.trigger_unix - now_unix : 0;
                cJSON_AddNumberToObject(item, "remaining_seconds",
                                        static_cast<double>(remaining_seconds));
                next_unix = task.trigger_unix;
            } else {
                // The old boot's monotonic deadline is not meaningful until SNTP is ready.
                cJSON_AddStringToObject(item, "time_status", "waiting_for_sync");
            }
        } else {
            // Legacy reminders created before a trusted wall clock have no cross-boot deadline.
            const uint64_t remaining_ms = task.trigger_ms > now_ms ? task.trigger_ms - now_ms : 0;
            cJSON_AddNumberToObject(item, "remaining_seconds",
                                    static_cast<double>((remaining_ms + 999) / 1000));
            if (now_unix > 0) {
                next_unix = now_unix + static_cast<int64_t>((remaining_ms + 999) / 1000);
            }
        }
    } else {
        next_unix = task.trigger_unix;
    }
    if (next_unix > 0) {
        cJSON_AddNumberToObject(item, "next_trigger_unix", static_cast<double>(next_unix));
        char buffer[kLocalTimeBufferSize];
        if (FormatLocalTime(next_unix, buffer, sizeof(buffer))) {
            cJSON_AddStringToObject(item, "next_trigger_local", buffer);
        }
    }

    switch (task.type) {
        case ReminderType::kDaily:
            cJSON_AddNumberToObject(item, "hour", task.daily_hour);
            cJSON_AddNumberToObject(item, "minute", task.daily_minute);
            break;
        case ReminderType::kWeekly:
            cJSON_AddNumberToObject(item, "weekday", task.weekly_weekday);
            cJSON_AddNumberToObject(item, "hour", task.weekly_hour);
            cJSON_AddNumberToObject(item, "minute", task.weekly_minute);
            break;
        case ReminderType::kRelative:
        case ReminderType::kAbsolute:
            break;
    }
    return item;
}

// The stored task after a create/update, so the model can confirm what was actually scheduled: the
// manager recomputes the next daily/weekly occurrence itself.
ToolResult DescribeTask(ReminderManager& manager, uint32_t id) {
    const int64_t now_unix = TrustedNowUnix();
    const uint64_t now_ms = NowMonotonicMs();
    for (const auto& task : manager.ListReminders()) {
        if (task.id != id) {
            continue;
        }
        CJsonUniquePtr json(TaskToJson(task, now_unix, now_ms));
        if (json == nullptr) {
            return std::unexpected("Failed to describe the reminder");
        }
        return json.release();
    }
    return std::unexpected("no reminder with id " + std::to_string(id));
}

// Flat schema, see BuildScheduleFromProperties(): every schedule field has a default, so the model
// only sends the ones its chosen type needs. String defaults are built from std::string on purpose:
// a bare literal would be stored in the bool alternative of Property's variant.
// |text_required| puts `text` on the schema's required list (create) instead of giving it a default
// (update, where omitting it keeps the current text).
PropertyList CreateProperties(bool text_required = true) {
    // Build incrementally instead of a large initializer_list: Property contains
    // several strings/variants/optionals and the aggregate temporary exceeded
    // ESP-IDF's 1536-byte task stack-frame limit.
    PropertyList properties;
    const int int_max = std::numeric_limits<int>::max();

    Property text = text_required ? Property("text", kPropertyTypeString)
                                  : Property("text", kPropertyTypeString, std::string());
    text.SetMaxLength(kMaxTextBytes);
    properties.AddProperty(text);
    properties.AddProperty(Property("type", kPropertyTypeString, std::string("relative")));
    properties.AddProperty(Property("action", kPropertyTypeString));

    Property song_id("song_id", kPropertyTypeString, std::string());
    song_id.SetMaxLength(128);
    properties.AddProperty(song_id);
    properties.AddProperty(Property("folder", kPropertyTypeInteger, 0, 0, 99));
    properties.AddProperty(Property("track", kPropertyTypeInteger, 0, 0, 255));

    properties.AddProperty(Property("delay_seconds", kPropertyTypeInteger, 0, 0, 30 * 24 * 60 * 60));
    properties.AddProperty(Property("trigger_unix", kPropertyTypeInteger, 0, 0, int_max));
    properties.AddProperty(Property("hour", kPropertyTypeInteger, -1, -1, 23));
    properties.AddProperty(Property("minute", kPropertyTypeInteger, -1, -1, 59));
    properties.AddProperty(Property("day_offset", kPropertyTypeInteger, -1, -1, 2));
    properties.AddProperty(Property("year", kPropertyTypeInteger, 0, 0, 2100));
    properties.AddProperty(Property("month", kPropertyTypeInteger, 0, 0, 12));
    properties.AddProperty(Property("day", kPropertyTypeInteger, 0, 0, 31));
    properties.AddProperty(Property("weekday", kPropertyTypeInteger, 0, 0, 6));
    return properties;
}

// Update fields use sentinels so omitted values never overwrite the stored schedule.
PropertyList UpdateProperties() {
    const int int_max = std::numeric_limits<int>::max();
    Property text("text", kPropertyTypeString, std::string());
    text.SetMaxLength(kMaxTextBytes);
    return PropertyList({
        Property("id", kPropertyTypeInteger, 1, int_max),
        text,
        Property("hour", kPropertyTypeInteger, -1, -1, 23),
        Property("minute", kPropertyTypeInteger, -1, -1, 59),
        Property("day_offset", kPropertyTypeInteger, -1, -1, 2),
        Property("year", kPropertyTypeInteger, 0, 0, 2100),
        Property("month", kPropertyTypeInteger, 0, 0, 12),
        Property("day", kPropertyTypeInteger, 0, 0, 31),
        Property("delay_seconds", kPropertyTypeInteger, 0, 0, 30 * 24 * 60 * 60),
        Property("trigger_unix", kPropertyTypeInteger, 0, 0, int_max),
    });
}


// Keep each MCP registration in its own function so temporary Property objects and
// callback closures do not inflate the startup function's stack frame.
void RegisterCreateReminderTool(ReminderManager& manager, ReminderSongValidator validate_song) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool(
        "self.reminders.create",
        "Create a time reminder. You MUST always explicitly provide `action`; it is required. "
        "Use action=speak for an ordinary spoken reminder. Use action=play_music ONLY for a song "
        "from the home LAN network music server: call self.music.list with query set to the requested "
        "title, then provide its exact song_id. Use action=play_tf_music ONLY for a song on the DFPlayer "
        "TF card: provide folder (1-99) and track (1-255), using the exact folder and track numbers "
        "identified from the TF-card catalogue; never call self.music.list for a TF-card request. "
        "For a named TF-card song, first call self.music.local_list with query set to the requested title; "
        "use the exact folder and track from the returned candidate. If multiple candidates are plausible, "
        "ask the user to choose; never guess. If the index is not imported or no candidate is found, explain "
        "that the TF-card song index is unavailable or the title was not found. Use self.music.local_control "
        "action=folder_tracks only as an optional count check, not as a way to identify a song by name. "
        "If the user asks for scheduled playback of a TF-card song, never downgrade it to action=speak "
        "or network action=play_music.\n"
        "For a compound request such as 'remind me to stretch, then play song X', create ONE "
        "composite reminder only: use action=play_music plus song_id for a network song, or "
        "action=play_tf_music plus folder and track for a TF-card song. The same task stores both "
        "actions: at the scheduled time the device plays the built-in Ding, speaks the saved text "
        "twice, and then automatically starts the selected song. Do NOT create separate reminders. "
        "Song playback follows the announcement automatically and NEVER depends on the user confirming "
        "completion. For a song-title clarification before creating the reminder, wait for the exact "
        "title and exact source (network library or TF card), then create this one composite task. "
        "Never guess song_id, folder, or track.\n"
        "The text is one natural spoken sentence (no emoji, at most 120 bytes, about 40 Chinese characters); "
        "for a compound reminder it describes the user's reminder, not merely 'play the song'.\n"
        "Choose the schedule with `type`:\n"
        "- relative: `delay_seconds` from now. The most reliable kind, and the right choice for "
        "every request phrased as a duration (\"in 30 minutes\", \"in 2 hours\").\n"
        "- absolute: provide `hour` and `minute`, plus either `year`/`month`/`day` for an explicit calendar date or `day_offset` (0=today, 1=tomorrow, 2=the day after tomorrow). If no date is stated, use day_offset=0.\n"
        "- daily: `hour` and `minute`, every day at that time.\n"
        "- weekly: `weekday` (0 = Sunday, 6 = Saturday), `hour` and `minute`, every week.\n"
        "For 'today at X', pass the explicit current year/month/day and hour/minute; if already "
        "past, report time-in-past and ask the user for a new time, never roll it to tomorrow. "
        "For tomorrow use day_offset=1; for the day after tomorrow use day_offset=2. For 'X "
        "o'clock' with no date use day_offset=0; a past time then rolls to tomorrow. For a named "
        "month/day, pass the full year/month/day and hour/minute. Never calculate trigger_unix; "
        "the device converts local date/time. trigger_unix is compatibility-only. hour/minute "
        "must be provided together; year/month/day must be provided together; never combine a "
        "calendar date with day_offset. If time-in-past or invalid-date is returned, explain it "
        "and ask the user to confirm a new time/date; do not silently retry. If the device returns "
        "`storage-full`, tell the user reminder storage is unavailable or full and the reminder was not created. "
        "Never claim success. Call "
        "`self.reminders.list` first when needed and check for duplicates.",
        CreateProperties(),
        [&manager, validate_song](const PropertyList& properties) -> ToolResult {
            ESP_LOGI(TAG,
                     "create args: type=%s trigger_unix=%d delay_seconds=%d hour=%d minute=%d "
                     "day_offset=%d date=%04d-%02d-%02d weekday=%d action=%s song_id=%s folder=%d track=%d text=%s",
                     properties["type"].value<std::string>().c_str(),
                     properties["trigger_unix"].value<int>(),
                     properties["delay_seconds"].value<int>(),
                     properties["hour"].value<int>(),
                     properties["minute"].value<int>(),
                     properties["day_offset"].value<int>(),
                     properties["year"].value<int>(),
                     properties["month"].value<int>(),
                     properties["day"].value<int>(),
                     properties["weekday"].value<int>(),
                     properties["action"].value<std::string>().c_str(),
                     properties["song_id"].value<std::string>().c_str(),
                     properties["folder"].value<int>(), properties["track"].value<int>(),
                     properties["text"].value<std::string>().c_str());
            Schedule schedule;
            std::string error = BuildScheduleFromProperties(properties, schedule);
            if (!error.empty()) {
                return std::unexpected(ErrorText(error));
            }
            const std::string text = properties["text"].value<std::string>();
            const std::string action_name = properties["action"].value<std::string>();
            const std::string song_id = properties["song_id"].value<std::string>();
            const int folder = properties["folder"].value<int>();
            const int track = properties["track"].value<int>();
            ReminderAction action;
            if (action_name == "speak") {
                action = ReminderAction::kSpeak;
                if (!song_id.empty() || folder != 0 || track != 0)
                    return std::unexpected("speak reminders cannot include song_id, folder, or track");
            } else if (action_name == "play_music") {
                action = ReminderAction::kPlayMusic;
                if (song_id.empty() || folder != 0 || track != 0)
                    return std::unexpected("play_music requires only song_id from self.music.list");
                std::string validation_error;
                if (!validate_song || !validate_song(song_id, validation_error)) {
                    return std::unexpected(validation_error.empty()
                        ? "Could not validate song_id; call self.music.list and retry."
                        : validation_error);
                }
            } else if (action_name == "play_tf_music") {
                action = ReminderAction::kPlayTfMusic;
                if (!song_id.empty() || folder < 1 || folder > 99 || track < 1 || track > 255)
                    return std::unexpected("play_tf_music requires folder=1..99 and track=1..255, and no song_id");
            } else {
                return std::unexpected("action must be speak, play_music, or play_tf_music");
            }
            const uint32_t id =
                manager.CreateReminder(text, schedule.type, schedule.delay_ms, schedule.trigger_unix,
                                       schedule.hour, schedule.minute, schedule.day_offset,
                                       schedule.year, schedule.month, schedule.day,
                                       schedule.daily_hour, schedule.daily_minute,
                                       schedule.weekly_weekday, schedule.weekly_hour,
                                       schedule.weekly_minute, error, action, song_id,
                                       folder, track);
            if (id == 0) {
                return std::unexpected(ErrorText(error));
            }
            return DescribeTask(manager, id);
        });
}

void RegisterListRemindersTool(ReminderManager& manager) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool(
        "self.reminders.list",
        "List active reminders and report the device clock (`now_unix`, `now_local`). "
        "Completed one-time reminders are excluded by default. Pass "
        "`include_completed=true` when the user explicitly asks for completed reminders or history; "
        "cancelled reminders are always excluded. Retained history is bounded by the device task "
        "limit and available NVS space. The returned `count` is the "
        "number of tasks in the returned `tasks` array. Every task includes `state_text`, a "
        "Chinese explanation of its exact status; use it when explaining reminders to the user. "
        "Important distinctions: `pending` is not due yet; `due` has reached its trigger time "
        "but has NOT been spoken; `awaiting_response` has already been spoken and is waiting for "
        "the user; `paused` has already been spoken but its response session ended, so it waits "
        "for the user to handle it. These four states all still need attention, but only the latter "
        "two have already been spoken. Use this tool before creating an absolute/daily/weekly "
        "reminder, and before cancelling or changing one. After a reminder is spoken, check for "
        "`awaiting_response` before interpreting the user's next utterance, even when it is short "
        "(such as `好的` or `知道了`).",
        PropertyList({Property("include_completed", kPropertyTypeBoolean, false)}),
        [&manager](const PropertyList& properties) -> ToolResult {
            const bool include_completed = properties["include_completed"].value<bool>();
            const auto tasks = manager.ListReminders(include_completed);
            CJsonUniquePtr root(cJSON_CreateObject());
            CJsonUniquePtr array(cJSON_CreateArray());
            if (root == nullptr || array == nullptr) {
                return std::unexpected("Failed to build the reminder list");
            }
            const int64_t now_unix = TrustedNowUnix();
            char now_local[kLocalTimeBufferSize] = "unavailable";
            if (now_unix > 0 && FormatLocalTime(now_unix, now_local, sizeof(now_local))) {
                cJSON_AddStringToObject(root.get(), "now_local", now_local);
            }
            ESP_LOGI(TAG, "list clock: now_unix=%lld now_local=%s",
                     static_cast<long long>(now_unix), now_local);
            cJSON_AddBoolToObject(root.get(), "clock_synced", now_unix > 0);
            if (now_unix > 0) {
                cJSON_AddNumberToObject(root.get(), "now_unix", static_cast<double>(now_unix));
            }
            cJSON_AddNumberToObject(root.get(), "count", static_cast<double>(tasks.size()));
            const uint64_t now_ms = NowMonotonicMs();
            for (const auto& task : tasks) {
                cJSON* item = TaskToJson(task, now_unix, now_ms);
                if (item == nullptr) {
                    return std::unexpected("Failed to build the reminder list");
                }
                if (!cJSON_AddItemToArray(array.get(), item)) {
                    cJSON_Delete(item);
                    return std::unexpected("Failed to build the reminder list");
                }
            }
            if (!cJSON_AddItemToObject(root.get(), "tasks", array.get())) {
                return std::unexpected("Failed to build the reminder list");
            }
            array.release();
            return root.release();
        });
}

void RegisterRespondReminderTool(ReminderManager& manager) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool(
        "self.reminders.respond",
        "Resolve one specific reminder after first calling `self.reminders.list` and reading its "
        "id and state. Pass that exact `id`. During an active reminder-response session, if the user "
        "clearly says the task is done, call this tool immediately before giving a conversational "
        "acknowledgement. Use action `complete` when the user confirms completion, including Chinese "
        "phrases such as '已经处理了', '我已经完成了', '我把这个任务已经完成了', "
        "'这个任务完成了', or '我去做了，已经做好了'. These are explicit completion confirmations, "
        "not casual acknowledgements. '好的' or '知道了' alone are NOT confirmation. Use action `snooze` when "
        "the user explicitly says they will handle it later (for example, '我等会再喝', "
        "'稍后看', '半小时后再提醒我'); provide `delay_seconds` in seconds. If no delay is "
        "specified, use 300 seconds. Action `complete` is valid for `pending`, `due`, "
        "`awaiting_response` and `paused`: use it when the user clearly says the task is already "
        "done and no reminder is needed, even if it has not been spoken yet. For recurring reminders, "
        "this completes the current occurrence and keeps the next scheduled occurrence. Action "
        "`snooze` is valid only for `awaiting_response` or `paused`. Use `cancel` when the "
        "user wants to delete or cancel the reminder rather than mark the task done. If the user "
        "asks a question, discusses the reminder, or says unrelated things without asking to "
        "postpone or confirm completion, DO NOT call this tool; leave the reminder unresolved. "
        "Never infer completion or snooze from arbitrary speech.",
        PropertyList({
            Property("id", kPropertyTypeInteger, 1, 65535),
            Property("action", kPropertyTypeString),
            Property("delay_seconds", kPropertyTypeInteger, 0, 0, 7 * 24 * 60 * 60),
        }),
        [&manager](const PropertyList& properties) -> ToolResult {
            const uint32_t id = static_cast<uint32_t>(properties["id"].value<int>());
            const std::string action = properties["action"].value<std::string>();
            if (action != "complete" && action != "snooze") {
                return std::unexpected("action must be complete or snooze");
            }
            uint64_t delay_ms = 0;
            if (action == "snooze") {
                const int delay_seconds = properties["delay_seconds"].value<int>();
                if (delay_seconds < 1 || delay_seconds > 7 * 24 * 60 * 60) {
                    return std::unexpected("snooze requires delay_seconds from 1 to 604800");
                }
                delay_ms = static_cast<uint64_t>(delay_seconds) * 1000;
            }
            std::string error;
            if (!manager.ResolveReminderResponse(id, action == "complete", delay_ms, error)) {
                return std::unexpected(error);
            }
            return true;
        });
}

void RegisterUpdateReminderTool(ReminderManager& manager) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool(
        "self.reminders.update",
        "Modify the text or schedule of an existing reminder; call `self.reminders.list` first. "
        "The reminder type cannot be changed. To change type, cancel the old reminder and create "
        "a new one. At least one field must be changed. A non-empty text replaces the current "
        "text; an empty or omitted text keeps it unchanged, and text cannot be cleared. "
        "For absolute reminders, hour and minute may be updated independently; omitted time/date "
        "parts retain their current values. day_offset (0=today, 1=tomorrow, 2=day after tomorrow) "
        "is relative to today and retains the current local time unless hour/minute are supplied. "
        "year/month/day parts may be updated independently and omitted parts retain the current "
        "date. Do not combine day_offset with calendar-date fields. Explicit dates in the past "
        "return time-in-past; ask the user for a new time and do not silently roll forward. "
        "For relative reminders, use delay_seconds. Time changes to daily/weekly reminders are "
        "not supported; text-only updates are allowed. Never calculate trigger_unix; it is "
        "compatibility-only. Successful updates return the reminder to pending. If the device "
        "returns `storage-full`, tell the user reminder storage is unavailable or full and the reminder was not "
        "modified; do not claim success.",
        UpdateProperties(), [&manager](const PropertyList& properties) -> ToolResult {
            const uint32_t id = static_cast<uint32_t>(properties["id"].value<int>());
            const std::string text = properties["text"].value<std::string>();
            const int hour = properties["hour"].value<int>();
            const int minute = properties["minute"].value<int>();
            const int day_offset = properties["day_offset"].value<int>();
            const int year = properties["year"].value<int>();
            const int month = properties["month"].value<int>();
            const int day = properties["day"].value<int>();
            const int delay_seconds = properties["delay_seconds"].value<int>();
            const int trigger_unix = properties["trigger_unix"].value<int>();

            std::string error;
            if (!manager.UpdateReminder(id, text, hour, minute, day_offset, year, month, day,
                                        delay_seconds, trigger_unix, error)) {
                return std::unexpected(ErrorText(error));
            }
            return DescribeTask(manager, id);
        });
}

void RegisterCancelReminderTool(ReminderManager& manager) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool("self.reminders.cancel",
                       "Cancel one reminder by `id` only when the user explicitly asks to cancel THAT specific "
                       "reminder. Read the id with `self.reminders.list` first; never guess it. A song-title "
                       "clarification alone is not permission to cancel an existing reminder. A compound "
                       "reminder with music is represented by one action=play_music task containing both the "
                       "spoken reminder text and song_id; do not split it into separate speak and play_music "
                       "tasks. Do not use cancel to mark a reminder as handled; use `self.reminders.respond` with "
                       "action `complete`. "
                       "If the device returns `storage-full`, tell the user reminder storage is unavailable or full "
                       "and the reminder was not cancelled; do not claim success.",
                       PropertyList({Property("id", kPropertyTypeInteger, 1,
                                              std::numeric_limits<int>::max())}),
                       [&manager](const PropertyList& properties) -> ToolResult {
                           const uint32_t id =
                               static_cast<uint32_t>(properties["id"].value<int>());
                           std::string error;
                           if (!manager.CancelReminder(id, error)) {
                               return std::unexpected(ErrorText(error));
                           }
                           return true;
                       });
}

void RegisterCancelAllRemindersTool(ReminderManager& manager) {
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddTool("self.reminders.cancel_all",
                       "Cancel every reminder stored on the device. Only use it when the user asks "
                       "to clear all of them. If the device returns `storage-full`, tell the user storage is "
                       "insufficient and the reminders were not cancelled; do not claim success.",
                       PropertyList(), [&manager](const PropertyList&) -> ToolResult {
                           std::string error;
                           if (!manager.CancelAll(error)) {
                               return std::unexpected(ErrorText(error));
                           }
                           return true;
                       });
}

}  // namespace

void RegisterReminderTools(ReminderManager& manager, ReminderSongValidator validate_song) {
    RegisterCreateReminderTool(manager, validate_song);
    RegisterListRemindersTool(manager);
    RegisterRespondReminderTool(manager);
    RegisterUpdateReminderTool(manager);
    RegisterCancelReminderTool(manager);
    RegisterCancelAllRemindersTool(manager);
    ESP_LOGI(TAG, "Reminder tools registered");
}

