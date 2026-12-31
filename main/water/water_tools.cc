#include "water_tools.h"

#include <esp_timer.h>

#include <cctype>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <cJSON.h>

#include "cjson_utils.h"
#include "mcp_server.h"
#include "water_purifier_client.h"

#define TAG "WaterTools"

namespace {

constexpr uint64_t kControlConfirmationTimeoutMs = 30 * 1000;

struct ControlSpec {
    std::string operation;
    std::string label;
    std::vector<std::string> commands;
    std::string confirmation_phrase;
    std::string warning;
    bool expected_reboot = false;
};

struct PendingControl {
    bool active = false;
    std::string challenge_id;
    ControlSpec spec;
    uint64_t expires_at_ms = 0;
};

std::mutex g_control_mutex;
PendingControl g_pending_control;
uint32_t g_next_challenge_id = 0;

uint64_t NowMonotonicMs() {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

bool BuildControlSpec(const std::string& operation, int filter_number, ControlSpec& spec,
                      std::string& error) {
    spec.operation = operation;

    if (operation == "flush") {
        spec.label = "启动系统冲洗";
        spec.commands = {"flush_start"};
        spec.confirmation_phrase = "确认启动系统冲洗";
    } else if (operation == "calibrate") {
        spec.label = "启动普通标定";
        spec.commands = {"start cal"};
        spec.confirmation_phrase = "确认启动普通标定";
    } else if (operation == "force_full") {
        // This is the single existing 'start full cal' command. The purifier's own web UI labels
        // this action '强制满水'; it is not a second, separate full-calibration command.
        spec.label = "强制满水（完整标定）";
        spec.commands = {"start full cal"};
        spec.confirmation_phrase = "确认执行强制满水";
    } else if (operation == "reset_filter") {
        if (filter_number < 1 || filter_number > 5) {
            error = "filter_number must be between 1 and 5 for reset_filter";
            return false;
        }
        spec.label = "重置 F" + std::to_string(filter_number) + " 滤芯寿命";
        spec.commands = {"reset f" + std::to_string(filter_number)};
        spec.confirmation_phrase =
            "确认重置F" + std::to_string(filter_number) + "滤芯寿命";
        if (filter_number == 4) {
            spec.warning = "F4 is the RO membrane life counter.";
        }
    } else if (operation == "reset_all_filters") {
        spec.label = "重置全部五级滤芯寿命";
        spec.commands = {"reset f1", "reset f2", "reset f3", "reset f4", "reset f5"};
        spec.confirmation_phrase = "确认重置全部五级滤芯寿命";
        spec.warning =
            "The purifier UI implements this as five separate reset commands. If the WebSocket "
            "disconnects during delivery, only some filter counters may be reset.";
    } else if (operation == "reset_error") {
        spec.label = "清除错误并恢复正常模式";
        spec.commands = {"reset error"};
        spec.confirmation_phrase = "确认清除错误并恢复正常模式";
    } else if (operation == "restart") {
        spec.label = "重启净水器";
        spec.commands = {R"({"cmd":"SYS_RESTART"})"};
        spec.confirmation_phrase = "确认重启净水器";
        spec.expected_reboot = true;
    } else if (operation == "clear_stats") {
        spec.label = "清除统计数据";
        spec.commands = {R"({"cmd":"SYS_CLEAR_STATS"})"};
        spec.confirmation_phrase = "我确认清除统计数据";
        spec.warning =
            "This permanently clears the purifier's statistics store and then restarts the purifier. "
            "The cleared statistics cannot be recovered.";
        spec.expected_reboot = true;
    } else if (operation == "factory_reset") {
        spec.label = "恢复出厂设置（清除存储）";
        spec.commands = {R"({"cmd":"SYS_FACTORY_RESET"})"};
        spec.confirmation_phrase = "我确认恢复出厂设置";
        spec.warning =
            "This clears the purifier's tank, filter-life and statistics stores, sets the tank to "
            "empty, resets all five filter-life counters, and restarts the purifier. This is "
            "destructive. The current firmware command does not indicate that Wi-Fi credentials "
            "or the entire ESP32 configuration are erased.";
        spec.expected_reboot = true;
    } else {
        error =
            "Unsupported operation. Choose flush, calibrate, force_full, reset_filter, reset_all_filters, "
            "reset_error, restart, clear_stats, or factory_reset.";
        return false;
    }

    return true;
}

std::string NormalizeConfirmation(std::string value) {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.erase(value.begin());
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }

    // Speech recognition may append a sentence-ending mark. Remove only trailing punctuation;
    // the words and their order must still match the required phrase exactly.
    bool removed = true;
    while (removed && !value.empty()) {
        removed = false;
        for (const char* suffix : {"。", "！", "？", "!", "?", ".", "；", ";", "，", ","}) {
            const std::string mark(suffix);
            if (value.size() >= mark.size() &&
                value.compare(value.size() - mark.size(), mark.size(), mark) == 0) {
                value.erase(value.size() - mark.size());
                removed = true;
                break;
            }
        }
    }
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.pop_back();
    }
    return value;
}

cJSON* PendingControlToJson(const PendingControl& pending) {
    cJSON* result = cJSON_CreateObject();
    if (result == nullptr) {
        return nullptr;
    }
    cJSON_AddStringToObject(result, "status", "awaiting_explicit_confirmation");
    cJSON_AddStringToObject(result, "operation", pending.spec.label.c_str());
    cJSON_AddStringToObject(result, "challenge_id", pending.challenge_id.c_str());
    cJSON_AddStringToObject(result, "required_confirmation_phrase",
                            pending.spec.confirmation_phrase.c_str());
    cJSON_AddNumberToObject(result, "expires_in_seconds", 30);
    if (!pending.spec.warning.empty()) {
        cJSON_AddStringToObject(result, "warning", pending.spec.warning.c_str());
    }
    return result;
}

ToolResult HandleControlRequest(const PropertyList& properties, WaterPurifierClient& client) {
    const std::string operation = properties["operation"].value<std::string>();
    const int filter_number = properties["filter_number"].value<int>();

    ControlSpec spec;
    std::string error;
    if (!BuildControlSpec(operation, filter_number, spec, error)) {
        return std::unexpected(error);
    }

    std::string live_status;
    if (!client.EnsureConnectedAndGetFreshStatus(live_status)) {
        return std::unexpected(
            "The purifier could not provide a fresh live snapshot within 15 seconds. "
            "No control request was created and no command was sent.");
    }

    const uint64_t now = NowMonotonicMs();
    PendingControl pending;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (g_pending_control.active && now < g_pending_control.expires_at_ms) {
            if (g_pending_control.spec.operation == spec.operation &&
                g_pending_control.spec.commands == spec.commands) {
                pending = g_pending_control;
            } else {
                return std::unexpected(
                    "Another purifier operation is awaiting confirmation. Ask the user to confirm "
                    "or cancel that exact operation first; do not replace it.");
            }
        } else {
            g_pending_control = PendingControl{};
            ++g_next_challenge_id;
            if (g_next_challenge_id == 0) {
                ++g_next_challenge_id;
            }
            g_pending_control.active = true;
            g_pending_control.challenge_id = std::to_string(g_next_challenge_id);
            g_pending_control.spec = std::move(spec);
            g_pending_control.expires_at_ms = now + kControlConfirmationTimeoutMs;
            pending = g_pending_control;
        }
    }

    cJSON* result = PendingControlToJson(pending);
    if (result == nullptr) {
        return std::unexpected("Unable to create the purifier confirmation request.");
    }
    return result;
}

ToolResult HandleControlConfirmation(const PropertyList& properties,
                                     WaterPurifierClient& client) {
    const std::string challenge_id = properties["challenge_id"].value<std::string>();
    const std::string spoken_confirmation =
        NormalizeConfirmation(properties["spoken_confirmation"].value<std::string>());
    if (challenge_id.empty() || spoken_confirmation.empty()) {
        return std::unexpected("challenge_id and spoken_confirmation are required.");
    }

    PendingControl confirmed;
    {
        std::lock_guard<std::mutex> lock(g_control_mutex);
        if (!g_pending_control.active) {
            return std::unexpected("There is no pending purifier operation to confirm.");
        }
        if (NowMonotonicMs() >= g_pending_control.expires_at_ms) {
            g_pending_control = PendingControl{};
            return std::unexpected("The 30-second confirmation window expired. Request the operation again.");
        }
        if (challenge_id != g_pending_control.challenge_id) {
            return std::unexpected("The challenge_id does not match the pending purifier operation.");
        }
        if (spoken_confirmation != g_pending_control.spec.confirmation_phrase) {
            return std::unexpected(
                "Confirmation did not match exactly. No command was sent. The pending request "
                "remains valid until its 30-second timeout. Ask the user to repeat the exact "
                "required phrase shown in the pending request.");
        }

        confirmed = g_pending_control;
        // Consume authorization before queueing. A repeated tool call can never send the same
        // authorized command a second time.
        g_pending_control = PendingControl{};
    }

    std::string live_status;
    if (!client.EnsureConnectedAndGetFreshStatus(live_status)) {
        return std::unexpected(
            "The purifier connection or live snapshot was unavailable after confirmation. No command was sent; "
            "the user must request the operation again.");
    }
    if (!client.QueueCommands(confirmed.spec.commands)) {
        return std::unexpected(
            "The purifier command queue is unavailable or busy. No command was accepted. "
            "The user must request the operation again.");
    }

    cJSON* result = cJSON_CreateObject();
    if (result == nullptr) {
        return std::unexpected("The command was queued, but the result message could not be created.");
    }
    cJSON_AddBoolToObject(result, "queued_for_transmission", true);
    cJSON_AddStringToObject(result, "operation", confirmed.spec.label.c_str());
    cJSON_AddBoolToObject(result, "device_execution_acknowledgement", false);
    cJSON_AddBoolToObject(result, "expected_device_reboot", confirmed.spec.expected_reboot);
    cJSON_AddNumberToObject(result, "commands_queued", static_cast<double>(confirmed.spec.commands.size()));
    cJSON_AddStringToObject(
        result, "important_note",
        "The command was accepted by the local WebSocket worker queue. The purifier firmware "
        "does not send an application-level execution acknowledgement. Do not claim that the "
        "physical operation completed; report that the command was submitted for transmission.");
    return result;
}

ToolResult HandleControlCancel(const PropertyList& properties) {
    const std::string challenge_id = properties["challenge_id"].value<std::string>();
    if (challenge_id.empty()) {
        return std::unexpected("challenge_id is required to cancel a pending operation.");
    }

    std::lock_guard<std::mutex> lock(g_control_mutex);
    if (!g_pending_control.active || g_pending_control.challenge_id != challenge_id) {
        return std::unexpected("No matching pending purifier operation was found.");
    }

    const std::string label = g_pending_control.spec.label;
    g_pending_control = PendingControl{};
    cJSON* result = cJSON_CreateObject();
    if (result == nullptr) {
        return std::unexpected("The pending operation was cancelled, but its result could not be created.");
    }
    cJSON_AddBoolToObject(result, "cancelled", true);
    cJSON_AddStringToObject(result, "operation", label.c_str());
    return result;
}

}  // namespace

void RegisterWaterTools(WaterPurifierClient& client) {
    auto& mcp_server = McpServer::GetInstance();

    mcp_server.AddTool(
        "self.water.get_status",
        "Read the live status of the household water purifier. Use this tool whenever the user "
        "asks about the purifier, its tank, operating state, water usage, production, booster pump, "
        "or filter status. The result is a recent device snapshot. If the tool reports that the "
        "device is unavailable or the snapshot is stale, tell the user that live data could not be "
        "read; never substitute remembered or cached values. Do not invent units or meanings for "
        "fields. When speaking decimal measurements from the snapshot, convert them into Chinese spoken words "
        "and do not output an Arabic numeral with a decimal point. For example, say '十二点五升' "
        "for 12.5 liters, '二十点四' for 20.4, and '零点八' for 0.8. Keep the integer and "
        "fraction together as one spoken number; never split them at the decimal point. The tds "
        "field is not a real water-quality measurement because the purifier's TDS sensor is not "
        "connected; treat its zero value as unavailable.",
        PropertyList(),
        [&client](const PropertyList&) -> ToolResult {
            std::string status_json;
            if (!client.EnsureConnectedAndGetFreshStatus(status_json)) {
                return std::unexpected(
                    "The water purifier could not connect or provide a fresh status snapshot within 15 seconds. "
                    "Do not answer with old values; tell the user live purifier data is unavailable.");
            }

            CJsonUniquePtr root(cJSON_Parse(status_json.c_str()));
            if (root == nullptr || !cJSON_IsObject(root.get())) {
                return std::unexpected("The water purifier returned an invalid status snapshot.");
            }
            return root.release();
        });

    Property phase("phase", kPropertyTypeString);
    phase.SetMaxLength(16);
    Property operation("operation", kPropertyTypeString, std::string());
    operation.SetMaxLength(32);
    Property filter_number("filter_number", kPropertyTypeInteger, 0, 0, 5);
    Property challenge_id("challenge_id", kPropertyTypeString, std::string());
    challenge_id.SetMaxLength(16);
    Property spoken_confirmation("spoken_confirmation", kPropertyTypeString, std::string());
    spoken_confirmation.SetMaxLength(96);

    mcp_server.AddTool(
        "self.water.control",
        "Safely control the household water purifier using a strict two-step authorization flow. "
        "This tool NEVER sends a command during phase=request.\n"
        "PHASE request: choose one operation and create a 30-second pending confirmation. Supported "
        "operation values: flush (system flush), calibrate (ordinary calibration), force_full "
        "(the existing 'start full cal' command, labelled '强制满水' by the purifier UI), "
        "reset_filter (requires filter_number 1-5), reset_all_filters (send the five existing filter reset commands), "
        "reset_error (clear error and force normal mode), "
        "restart (reboot purifier), clear_stats (irreversibly clear statistics then reboot), and "
        "factory_reset (clear tank/filter/statistics stores, set tank empty, reset all five filter "
        "counters, then reboot). The factory-reset command does not indicate that Wi-Fi credentials "
        "or all ESP32 configuration are erased. After request, tell the user what will happen and "
        "read the exact required_confirmation_phrase from the result. For clear_stats and "
        "factory_reset, explain the destructive consequences before asking for the exact phrase.\n"
        "PHASE confirm: call only after the user has actually spoken the exact required phrase. Pass "
        "the latest user utterance verbatim in spoken_confirmation and the returned challenge_id. "
        "Never copy the required phrase into spoken_confirmation yourself. A vague 'yes', 'okay', "
        "'嗯', or '好' is NOT authorization. The device checks an exact phrase match, a matching "
        "challenge_id, a 30-second timeout, and a fresh live connection. Authorization is consumed "
        "before the command is queued, so it can be used only once.\n"
        "PHASE cancel: use only when the user explicitly cancels or declines the pending operation; "
        "pass its challenge_id.\n"
        "The purifier WebSocket protocol has no execution acknowledgement. After confirm succeeds, "
        "call self.water.get_status once to obtain a fresh snapshot. Report only what that snapshot "
        "actually shows; if it does not prove the requested operation completed, say the command was "
        "queued for transmission but completion cannot be confirmed. Never claim physical completion "
        "from a successful local queue operation. For restart/clear_stats/factory_reset, the device is "
        "expected to reboot. Never retry a command automatically after a timeout or ambiguous result; "
        "ask the user to request it again.",
        PropertyList({phase, operation, filter_number, challenge_id, spoken_confirmation}),
        [&client](const PropertyList& properties) -> ToolResult {
            const std::string requested_phase = properties["phase"].value<std::string>();
            if (requested_phase == "request") {
                if (properties["operation"].value<std::string>().empty()) {
                    return std::unexpected("operation is required for phase=request.");
                }
                return HandleControlRequest(properties, client);
            }
            if (requested_phase == "confirm") {
                return HandleControlConfirmation(properties, client);
            }
            if (requested_phase == "cancel") {
                return HandleControlCancel(properties);
            }
            return std::unexpected("phase must be request, confirm, or cancel.");
        });
}
