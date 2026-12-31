#ifndef WATER_PURIFIER_CLIENT_H_
#define WATER_PURIFIER_CLIENT_H_

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>

class WaterPurifierClient {
public:
    WaterPurifierClient() = default;
    WaterPurifierClient(const WaterPurifierClient&) = delete;
    WaterPurifierClient& operator=(const WaterPurifierClient&) = delete;

    // Starts one low-priority worker. The worker owns the persistent WebSocket and reconnects
    // independently, so MCP calls never perform network I/O on the Application task.
    // The worker is created only for a live status/control request and exits after 10 idle minutes.
    void Start();
    void Stop();
    bool EnsureConnectedAndGetFreshStatus(std::string& json, uint32_t timeout_ms = 15000);

    // Returns only a currently connected snapshot received within the freshness window.
    bool GetLatestStatus(std::string& json) const;

    // Queues one command for the WebSocket worker. This never performs network I/O on the caller.
    // The purifier protocol has no command acknowledgement, so true means queued, not executed.
    bool QueueCommand(const std::string& command);
    bool QueueCommands(const std::vector<std::string>& commands);

private:
    static void TaskEntry(void* arg);
    void Run();

    mutable std::mutex mutex_;
    std::string latest_json_;
    int64_t last_update_us_ = 0;
    std::deque<std::string> queued_commands_;
    bool command_in_flight_ = false;
    std::atomic<bool> started_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> snapshot_received_{false};
    std::atomic<bool> ever_received_snapshot_{false};
    std::atomic<bool> stop_requested_{false};
    mutable std::atomic<int64_t> last_activity_us_{0};
    std::atomic<int64_t> started_at_us_{0};
};

#endif  // WATER_PURIFIER_CLIENT_H_
