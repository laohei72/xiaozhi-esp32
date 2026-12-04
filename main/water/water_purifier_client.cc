#include "water_purifier_client.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <cJSON.h>

#include <algorithm>
#include <memory>
#include <string>
#include <utility>

#include "board.h"

#define TAG "WaterPurifier"

namespace {

constexpr char kWaterPurifierUrl[] = "ws://192.168.3.147/ws";
constexpr int kWebSocketConnectId = 2;
constexpr size_t kMaxSnapshotBytes = 8192;
constexpr size_t kMaxCommandBytes = 256;
constexpr size_t kMaxQueuedCommands = 5;
constexpr int64_t kSnapshotFreshnessUs = 3500000;
constexpr int64_t kNoDataReconnectUs = 5000000;
constexpr uint32_t kInitialReconnectDelayMs = 5000;
constexpr uint32_t kMaxReconnectDelayMs = 60000;
constexpr EventBits_t kDisconnectedBit = (1U << 0);
constexpr TickType_t kCommandPollTicks = pdMS_TO_TICKS(100);

bool IsWaterPurifierSnapshot(const char* data, size_t length) {
    if (data == nullptr || length == 0 || length > kMaxSnapshotBytes) {
        return false;
    }

    cJSON* root = cJSON_ParseWithLength(data, length);
    if (root == nullptr) {
        return false;
    }

    const cJSON* overlay = cJSON_GetObjectItem(root, "overlay");
    const cJSON* tank_percent = cJSON_GetObjectItem(root, "tank_p");
    const cJSON* tank_volume = cJSON_GetObjectItem(root, "tank_v");
    const cJSON* filters = cJSON_GetObjectItem(root, "filters");
    const bool valid = cJSON_IsObject(root) && cJSON_IsString(overlay) &&
                       cJSON_IsNumber(tank_percent) && cJSON_IsNumber(tank_volume) &&
                       cJSON_IsObject(filters);
    cJSON_Delete(root);
    return valid;
}

}  // namespace

void WaterPurifierClient::Start() {
    bool expected = false;
    if (!started_.compare_exchange_strong(expected, true)) {
        return;
    }

    if (xTaskCreate(TaskEntry, "water_ws", 8192, this, 2, nullptr) != pdPASS) {
        started_.store(false);
        ESP_LOGE(TAG, "Failed to create WebSocket worker task");
    }
}

void WaterPurifierClient::TaskEntry(void* arg) {
    auto* client = static_cast<WaterPurifierClient*>(arg);
    client->Run();
    vTaskDelete(nullptr);
}

void WaterPurifierClient::Run() {
    uint32_t reconnect_delay_ms = kInitialReconnectDelayMs;
    for (;;) {
        auto* network = Board::GetInstance().GetNetwork();
        if (network == nullptr) {
            connected_.store(false);
            vTaskDelay(pdMS_TO_TICKS(reconnect_delay_ms));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        auto websocket = network->CreateWebSocket(kWebSocketConnectId);
        if (websocket == nullptr) {
            ESP_LOGW(TAG, "Unable to create WebSocket; retrying");
            connected_.store(false);
            vTaskDelay(pdMS_TO_TICKS(reconnect_delay_ms));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        EventGroupHandle_t events = xEventGroupCreate();
        if (events == nullptr) {
            ESP_LOGE(TAG, "Unable to create WebSocket event group");
            connected_.store(false);
            vTaskDelay(pdMS_TO_TICKS(reconnect_delay_ms));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        websocket->SetReceiveBufferSize(kMaxSnapshotBytes);
        snapshot_received_.store(false);
        websocket->OnData([this](const char* data, size_t length, bool binary) {
            if (binary || !IsWaterPurifierSnapshot(data, length)) {
                return;
            }

            std::lock_guard<std::mutex> lock(mutex_);
            latest_json_.assign(data, length);
            last_update_us_ = esp_timer_get_time();
            snapshot_received_.store(true);
        });
        websocket->OnDisconnected([this, events]() {
            connected_.store(false);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                latest_json_.clear();
                last_update_us_ = 0;
                queued_commands_.clear();
            }
            xEventGroupSetBits(events, kDisconnectedBit);
        });

        // A reconnect must obtain a new snapshot before the MCP tool can report live values.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latest_json_.clear();
            last_update_us_ = 0;
            queued_commands_.clear();
            command_in_flight_ = false;
        }

        ESP_LOGI(TAG, "Connecting to water purifier: %s", kWaterPurifierUrl);
        auto result = websocket->Connect(kWaterPurifierUrl);
        if (!result) {
            connected_.store(false);
            ESP_LOGW(TAG, "Water purifier connection failed: %s",
                     result.error().ToString().c_str());
        } else {
            connected_.store(websocket->IsConnected());
            const int64_t connected_at_us = esp_timer_get_time();
            ESP_LOGI(TAG, "Water purifier WebSocket connected");
            // The purifier currently pushes a snapshot on connect. Requesting telemetry as well
            // matches its existing browser client and asks for an immediate full synchronization.
            if (!websocket->Send("telemetry")) {
                ESP_LOGW(TAG, "Could not send telemetry request; waiting for server push");
            }

            while (websocket->IsConnected()) {
                std::string command;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (!queued_commands_.empty() && !command_in_flight_) {
                        command = std::move(queued_commands_.front());
                        queued_commands_.pop_front();
                        command_in_flight_ = true;
                    }
                }

                if (!command.empty()) {
                    const bool sent = websocket->Send(command);
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        command_in_flight_ = false;
                    }
                    if (sent) {
                        ESP_LOGI(TAG, "Purifier control command sent to WebSocket");
                    } else {
                        ESP_LOGW(TAG, "Failed to send purifier control command");
                        break;
                    }
                }

                const EventBits_t bits =
                    xEventGroupWaitBits(events, kDisconnectedBit, pdTRUE, pdFALSE,
                                        kCommandPollTicks);
                if ((bits & kDisconnectedBit) != 0) {
                    break;
                }

                int64_t last_update = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    last_update = last_update_us_;
                }
                // Give the server time to push its initial snapshot after the WebSocket
                // handshake. A zero last_update means "not received yet", not "timed out".
                const int64_t snapshot_reference_us =
                    last_update != 0 ? last_update : connected_at_us;
                if (esp_timer_get_time() - snapshot_reference_us > kNoDataReconnectUs) {
                    ESP_LOGW(TAG, "No recent water purifier snapshot within 5 seconds; reconnecting");
                    break;
                }
            }
        }

        connected_.store(false);
        websocket->Close();
        // Destroy the WebSocket before deleting the event group: its receive task may still invoke
        // OnDisconnected while the transport is being joined.
        websocket.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queued_commands_.clear();
            command_in_flight_ = false;
        }
        vEventGroupDelete(events);
        if (snapshot_received_.load()) {
            // A previously healthy connection recovered; start the next outage at the
            // short retry interval instead of carrying forward an old failure backoff.
            reconnect_delay_ms = kInitialReconnectDelayMs;
        } else {
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
        }
        ESP_LOGI(TAG, "Next purifier reconnect attempt in %lu ms",
                 static_cast<unsigned long>(reconnect_delay_ms));
        vTaskDelay(pdMS_TO_TICKS(reconnect_delay_ms));
    }
}

bool WaterPurifierClient::GetLatestStatus(std::string& json) const {
    if (!connected_.load()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load() || latest_json_.empty() || last_update_us_ == 0 ||
        esp_timer_get_time() - last_update_us_ > kSnapshotFreshnessUs) {
        return false;
    }

    json = latest_json_;
    return true;
}

bool WaterPurifierClient::QueueCommand(const std::string& command) {
    return QueueCommands(std::vector<std::string>{command});
}

bool WaterPurifierClient::QueueCommands(const std::vector<std::string>& commands) {
    if (commands.empty() || commands.size() > kMaxQueuedCommands || !connected_.load()) {
        return false;
    }
    for (const auto& command : commands) {
        if (command.empty() || command.size() > kMaxCommandBytes) {
            return false;
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_.load() || !queued_commands_.empty() || command_in_flight_) {
        return false;
    }

    for (const auto& command : commands) {
        queued_commands_.push_back(command);
    }
    return true;
}
