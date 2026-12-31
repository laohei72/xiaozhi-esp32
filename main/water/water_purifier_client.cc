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
constexpr int64_t kIdleTimeoutUs = 10LL * 60 * 1000000;
constexpr int64_t kInitialConnectionTimeoutUs = 20LL * 1000000;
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
    if (!started_.compare_exchange_strong(expected, true)) return;

    const int64_t now = esp_timer_get_time();
    started_at_us_.store(now);
    last_activity_us_.store(now);
    ever_received_snapshot_.store(false);
    stop_requested_.store(false);
    if (xTaskCreate(TaskEntry, "water_ws", 8192, this, 2, nullptr) != pdPASS) {
        started_.store(false);
        stop_requested_.store(false);
        ESP_LOGE(TAG, "Failed to create WebSocket worker task");
    }
}

void WaterPurifierClient::Stop() {
    stop_requested_.store(true);
}

bool WaterPurifierClient::EnsureConnectedAndGetFreshStatus(std::string& json,
                                                            uint32_t timeout_ms) {
    const int64_t deadline_us = esp_timer_get_time() +
        static_cast<int64_t>(timeout_ms) * 1000;
    do {
        if (!started_.load()) {
            Start();
            if (!started_.load()) return false;
        }
        if (GetLatestStatus(json)) return true;
        vTaskDelay(pdMS_TO_TICKS(50));
    } while (esp_timer_get_time() < deadline_us);
    return GetLatestStatus(json);
}

void WaterPurifierClient::TaskEntry(void* arg) {
    auto* client = static_cast<WaterPurifierClient*>(arg);
    client->Run();
    client->connected_.store(false);
    {
        std::lock_guard<std::mutex> lock(client->mutex_);
        client->latest_json_.clear();
        client->last_update_us_ = 0;
        client->queued_commands_.clear();
        client->command_in_flight_ = false;
    }
    client->stop_requested_.store(false);
    client->started_.store(false);
    ESP_LOGI(TAG, "WebSocket worker exiting; task deletion releases its stack");
    vTaskDelete(nullptr);
}

void WaterPurifierClient::Run() {
    uint32_t reconnect_delay_ms = kInitialReconnectDelayMs;
    auto waitBeforeRetry = [this](uint32_t delay_ms) {
        const uint32_t slices = (delay_ms + 99) / 100;
        for (uint32_t i = 0; i < slices; ++i) {
            if (stop_requested_.load()) return false;
            if (!ever_received_snapshot_.load() &&
                esp_timer_get_time() - started_at_us_.load() >= kInitialConnectionTimeoutUs) return false;
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        return !stop_requested_.load();
    };

    while (!stop_requested_.load()) {
        const int64_t now = esp_timer_get_time();
        if (ever_received_snapshot_.load() && now - last_activity_us_.load() >= kIdleTimeoutUs) {
            ESP_LOGI(TAG, "Purifier WebSocket idle for 10 minutes; stopping worker");
            break;
        }
        if (!ever_received_snapshot_.load() && now - started_at_us_.load() >= kInitialConnectionTimeoutUs) {
            ESP_LOGW(TAG, "Purifier connection did not produce a fresh snapshot; stopping worker");
            break;
        }

        auto* network = Board::GetInstance().GetNetwork();
        if (network == nullptr) {
            connected_.store(false);
            if (!waitBeforeRetry(reconnect_delay_ms)) break;
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        auto websocket = network->CreateWebSocket(kWebSocketConnectId);
        if (websocket == nullptr) {
            ESP_LOGW(TAG, "Unable to create WebSocket; retrying");
            connected_.store(false);
            if (!waitBeforeRetry(reconnect_delay_ms)) break;
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        EventGroupHandle_t events = xEventGroupCreate();
        if (events == nullptr) {
            ESP_LOGE(TAG, "Unable to create WebSocket event group");
            connected_.store(false);
            websocket.reset();
            if (!waitBeforeRetry(reconnect_delay_ms)) break;
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
            continue;
        }

        websocket->SetReceiveBufferSize(kMaxSnapshotBytes);
        snapshot_received_.store(false);
        websocket->OnData([this](const char* data, size_t length, bool binary) {
            if (binary || !IsWaterPurifierSnapshot(data, length)) return;
            std::lock_guard<std::mutex> lock(mutex_);
            latest_json_.assign(data, length);
            last_update_us_ = esp_timer_get_time();
            snapshot_received_.store(true);
            ever_received_snapshot_.store(true);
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
            ESP_LOGW(TAG, "Water purifier connection failed: %s", result.error().ToString().c_str());
        } else {
            connected_.store(websocket->IsConnected());
            const int64_t connected_at_us = esp_timer_get_time();
            ESP_LOGI(TAG, "Water purifier WebSocket connected");
            if (!websocket->Send("telemetry")) {
                ESP_LOGW(TAG, "Could not send telemetry request; waiting for server push");
            }

            while (websocket->IsConnected() && !stop_requested_.load()) {
                if (ever_received_snapshot_.load() &&
                    esp_timer_get_time() - last_activity_us_.load() >= kIdleTimeoutUs) {
                    ESP_LOGI(TAG, "Purifier WebSocket idle for 10 minutes; closing connection");
                    break;
                }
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
                    if (sent) ESP_LOGI(TAG, "Purifier control command sent to WebSocket");
                    else {
                        ESP_LOGW(TAG, "Failed to send purifier control command");
                        break;
                    }
                }
                const EventBits_t bits =
                    xEventGroupWaitBits(events, kDisconnectedBit, pdTRUE, pdFALSE, kCommandPollTicks);
                if ((bits & kDisconnectedBit) != 0) break;

                int64_t last_update = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    last_update = last_update_us_;
                }
                const int64_t snapshot_reference_us = last_update != 0 ? last_update : connected_at_us;
                if (esp_timer_get_time() - snapshot_reference_us > kNoDataReconnectUs) {
                    ESP_LOGW(TAG, "No recent water purifier snapshot within 5 seconds; reconnecting");
                    break;
                }
            }
        }

        connected_.store(false);
        websocket->Close();
        websocket.reset();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queued_commands_.clear();
            command_in_flight_ = false;
        }
        vEventGroupDelete(events);
        if (stop_requested_.load()) break;

        reconnect_delay_ms = snapshot_received_.load()
            ? kInitialReconnectDelayMs : std::min(reconnect_delay_ms * 2, kMaxReconnectDelayMs);
        ESP_LOGI(TAG, "Next purifier reconnect attempt in %lu ms", static_cast<unsigned long>(reconnect_delay_ms));
        if (!waitBeforeRetry(reconnect_delay_ms)) break;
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
    last_activity_us_.store(esp_timer_get_time());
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
    last_activity_us_.store(esp_timer_get_time());
    return true;
}
