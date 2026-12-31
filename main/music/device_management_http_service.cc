#include "device_management_http_service.h"

#include <atomic>
#include <mutex>

#include <esp_log.h>
#include <esp_timer.h>

#include "music_index_http_server.h"
#include "wifi_ota_http_server.h"

namespace DeviceManagementHttpService {
namespace {

constexpr char kTag[] = "DeviceManagementHttp";
constexpr int64_t kIdleTimeoutUs = 10LL * 60 * 1000000;
std::mutex g_mutex;
std::atomic<bool> g_running{false};
std::atomic<int64_t> g_last_activity_us{0};

void StopLocked() {
    g_running.store(false);
    MusicIndexHttpServer::Stop();
    WifiOtaHttpServer::Stop();
    g_last_activity_us.store(0);
}

}  // namespace

bool Start() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_running.load()) {
        g_last_activity_us.store(esp_timer_get_time());
        return true;
    }

    if (!MusicIndexHttpServer::Start()) return false;
    if (!WifiOtaHttpServer::Start()) {
        MusicIndexHttpServer::Stop();
        return false;
    }

    g_last_activity_us.store(esp_timer_get_time());
    g_running.store(true);
    ESP_LOGI(kTag, "Device management HTTP services started; idle timeout is 10 minutes");
    return true;
}

void Stop() {
    std::lock_guard<std::mutex> lock(g_mutex);
    StopLocked();
}

void NotifyActivity() {
    if (g_running.load()) g_last_activity_us.store(esp_timer_get_time());
}

void CheckIdle() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_running.load()) return;
    const int64_t now = esp_timer_get_time();
    if (now - g_last_activity_us.load() < kIdleTimeoutUs) return;
    ESP_LOGI(kTag, "No HTTP activity for 10 minutes; stopping device management services");
    StopLocked();
}

}  // namespace DeviceManagementHttpService
