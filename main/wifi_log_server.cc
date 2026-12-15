#include "wifi_log_server.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include <mutex>

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

namespace WifiLogServer {
namespace {
constexpr char kTag[] = "WifiLogServer";
constexpr int kPort = 2323;
constexpr size_t kQueueCapacity = 8192;
constexpr size_t kChunkSize = 512;
constexpr uint32_t kIdleTimeoutMs = 10 * 60 * 1000;
constexpr uint32_t kMaximumRuntimeMs = 30 * 60 * 1000;
constexpr uint32_t kSelectTimeoutMs = 100;

uint8_t logQueue[kQueueCapacity];
size_t queueHead = 0;
size_t queueTail = 0;
size_t queueCount = 0;
portMUX_TYPE queueMux = portMUX_INITIALIZER_UNLOCKED;
vprintf_like_t originalVprintf = nullptr;
bool hookInstalled = false;

std::mutex taskMutex;
TaskHandle_t serverTaskHandle = nullptr;
std::atomic<bool> running{false};
std::atomic<bool> mirrorEnabled{false};
std::atomic<bool> stopRequested{false};
std::atomic<int> socketCount{0};
std::atomic<uint32_t> startedAtMs{0};
std::atomic<uint32_t> lastActivityMs{0};

uint32_t NowMs() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000);
}

void MarkActivity() {
    lastActivityMs.store(NowMs(), std::memory_order_relaxed);
}

void Enqueue(const char* data, size_t length) {
    if (data == nullptr || length == 0) return;
    portENTER_CRITICAL(&queueMux);
    for (size_t i = 0; i < length; ++i) {
        if (queueCount == kQueueCapacity) {
            queueTail = (queueTail + 1) % kQueueCapacity;
            --queueCount;
        }
        logQueue[queueHead] = static_cast<uint8_t>(data[i]);
        queueHead = (queueHead + 1) % kQueueCapacity;
        ++queueCount;
    }
    portEXIT_CRITICAL(&queueMux);
}

void ClearQueue() {
    portENTER_CRITICAL(&queueMux);
    queueHead = queueTail = queueCount = 0;
    portEXIT_CRITICAL(&queueMux);
}

void UsbOnlyLog(const char* format, ...) {
    va_list args;
    va_start(args, format);
    if (originalVprintf != nullptr) {
        originalVprintf(format, args);
    } else {
        vprintf(format, args);
    }
    va_end(args);
}

int TeeVprintf(const char* format, va_list args) {
    va_list outputArgs;
    va_copy(outputArgs, args);
    const int outputResult = originalVprintf != nullptr
        ? originalVprintf(format, outputArgs)
        : vprintf(format, outputArgs);
    va_end(outputArgs);

    if (mirrorEnabled.load(std::memory_order_relaxed)) {
        char buffer[kChunkSize];
        va_list copyArgs;
        va_copy(copyArgs, args);
        const int formatted = vsnprintf(buffer, sizeof(buffer), format, copyArgs);
        va_end(copyArgs);
        if (formatted > 0) {
            const size_t length = static_cast<size_t>(formatted) < sizeof(buffer)
                ? static_cast<size_t>(formatted) : sizeof(buffer) - 1;
            Enqueue(buffer, length);
        }
    }
    return outputResult;
}

size_t Dequeue(uint8_t* output, size_t capacity) {
    portENTER_CRITICAL(&queueMux);
    const size_t count = queueCount < capacity ? queueCount : capacity;
    for (size_t i = 0; i < count; ++i) {
        output[i] = logQueue[queueTail];
        queueTail = (queueTail + 1) % kQueueCapacity;
    }
    queueCount -= count;
    portEXIT_CRITICAL(&queueMux);
    return count;
}

bool IsWouldBlock(int error) {
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
}

void CloseTrackedSocket(int& fd, const char* reason) {
    if (fd < 0) return;
    const int closing = fd;
    fd = -1;
    shutdown(closing, SHUT_RDWR);
    if (close(closing) != 0) {
        const int error = errno;
        ESP_LOGE(kTag, "close(fd=%d) failed, errno=%d (%s); tracked count retained",
                 closing, error, strerror(error));
        return;
    }
    const int remaining = socketCount.fetch_sub(1, std::memory_order_relaxed) - 1;
    ESP_LOGI(kTag, "socket closed fd=%d reason=%s tracked_open=%d",
             closing, reason, remaining);
}

void CloseClient(int& clientSocket, const char* reason) {
    if (clientSocket >= 0) {
        ESP_LOGW(kTag, "TCP client disconnected: %s", reason);
        CloseTrackedSocket(clientSocket, reason);
    }
}

bool AcceptReady(int listenSocket) {
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(listenSocket, &readSet);
    timeval timeout{0, 0};
    const int ready = select(listenSocket + 1, &readSet, nullptr, nullptr, &timeout);
    if (ready < 0) {
        const int error = errno;
        ESP_LOGE(kTag, "select(listener) failed, errno=%d (%s)", error, strerror(error));
        return false;
    }
    return ready > 0 && FD_ISSET(listenSocket, &readSet);
}

int AcceptClient(int listenSocket) {
    sockaddr_in peer{};
    socklen_t peerLength = sizeof(peer);
    const int client = accept(listenSocket, reinterpret_cast<sockaddr*>(&peer), &peerLength);
    if (client < 0) {
        const int error = errno;
        ESP_LOGE(kTag, "accept() failed, errno=%d (%s)", error, strerror(error));
        return -1;
    }

    socketCount.fetch_add(1, std::memory_order_relaxed);
    ESP_LOGI(kTag, "socket opened fd=%d type=client tracked_open=%d",
             client, socketCount.load(std::memory_order_relaxed));

    timeval sendTimeout{1, 0};
    setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
#ifdef CONFIG_LWIP_SO_LINGER
    // This is a diagnostic stream: discard unsent log bytes on disconnect so a
    // closed client does not retain a TCP control block through the 2*MSL period.
    // SO_LINGER=0 is intentionally abortive; log delivery is best-effort.
    struct linger abortiveClose {};
    abortiveClose.l_onoff = 1;
    abortiveClose.l_linger = 0;
    if (setsockopt(client, SOL_SOCKET, SO_LINGER, &abortiveClose,
                   sizeof(abortiveClose)) != 0) {
        const int error = errno;
        ESP_LOGW(kTag, "failed to enable SO_LINGER on client fd=%d, errno=%d (%s)",
                 client, error, strerror(error));
    } else {
        UsbOnlyLog("[WifiLogServer] client SO_LINGER=0 enabled fd=%d\\n", client);
    }
#else
    ESP_LOGW(kTag, "SO_LINGER support is disabled in lwIP; client close may retain TCP state");
#endif
    int noDelay = 1;
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));

    char peerIp[INET_ADDRSTRLEN] = {};
    inet_ntoa_r(peer.sin_addr, peerIp, sizeof(peerIp));
    ESP_LOGI(kTag, "TCP client CONNECTED from %s:%u",
             peerIp, static_cast<unsigned>(ntohs(peer.sin_port)));
    UsbOnlyLog("[WifiLogServer] accepted client fd=%d peer=%s:%u\n",
               client, peerIp, static_cast<unsigned>(ntohs(peer.sin_port)));
    MarkActivity();

    static constexpr char banner[] =
        "\r\n[NETLOG] Xiaozhi TCP log stream connected on port 2323\r\n";
    const int sent = send(client, banner, sizeof(banner) - 1, 0);
    if (sent < 0) {
        const int error = errno;
        ESP_LOGE(kTag, "initial banner send failed, errno=%d (%s)", error, strerror(error));
        UsbOnlyLog("[WifiLogServer] banner send FAILED fd=%d errno=%d (%s)\n",
                   client, error, strerror(error));
        int failed = client;
        CloseTrackedSocket(failed, "initial banner send failed");
        return -1;
    }
    if (static_cast<size_t>(sent) < sizeof(banner) - 1) {
        Enqueue(banner + sent, sizeof(banner) - 1 - static_cast<size_t>(sent));
    } else {
        MarkActivity();
    }
    UsbOnlyLog("[WifiLogServer] banner send result=%d expected=%u fd=%d\n",
               sent, static_cast<unsigned>(sizeof(banner) - 1), client);
    return client;
}

void LogServerTask(void*) {
    int listenSocket = -1;
    int clientSocket = -1;
    bool firstQueuedPayloadReported = false;
    uint32_t lastStatsMs = NowMs();

    listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listenSocket < 0) {
        const int error = errno;
        ESP_LOGE(kTag, "socket(listener) failed, errno=%d (%s)", error, strerror(error));
        goto cleanup;
    }
    socketCount.fetch_add(1, std::memory_order_relaxed);
    ESP_LOGI(kTag, "socket opened fd=%d type=listener tracked_open=%d",
             listenSocket, socketCount.load(std::memory_order_relaxed));

    {
        int reuse = 1;
        setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kPort);
        address.sin_addr.s_addr = htonl(INADDR_ANY);

        if (bind(listenSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            const int error = errno;
            ESP_LOGE(kTag, "bind(port %d) failed, errno=%d (%s)", kPort, error, strerror(error));
            goto cleanup;
        }
        if (listen(listenSocket, 2) != 0) {
            const int error = errno;
            ESP_LOGE(kTag, "listen(port %d) failed, errno=%d (%s)", kPort, error, strerror(error));
            goto cleanup;
        }
    }

    ESP_LOGI(kTag, "TCP log server LISTENING on 0.0.0.0:%d; idle_timeout=%u s max_runtime=%u s",
             kPort, kIdleTimeoutMs / 1000, kMaximumRuntimeMs / 1000);
    UsbOnlyLog("[WifiLogServer] listener ready port=%d fd=%d\n", kPort, listenSocket);
#ifdef CONFIG_LWIP_MAX_SOCKETS
    ESP_LOGI(kTag, "CONFIG_LWIP_MAX_SOCKETS=%d", CONFIG_LWIP_MAX_SOCKETS);
#else
    ESP_LOGW(kTag, "CONFIG_LWIP_MAX_SOCKETS is not visible to this translation unit");
#endif
#ifdef CONFIG_LWIP_SO_LINGER
    ESP_LOGI(kTag, "CONFIG_LWIP_SO_LINGER=enabled");
#else
    ESP_LOGW(kTag, "CONFIG_LWIP_SO_LINGER=disabled");
#endif

    while (!stopRequested.load(std::memory_order_relaxed)) {
        const uint32_t now = NowMs();
        if (now - lastStatsMs >= 30000) {
            // Keep the periodic resource monitor on USB only. If this line entered the
            // mirrored stream, its own transmission would continually renew the idle timer.
            UsbOnlyLog("[WifiLogServer] socket monitor: running=%d listener=%d client=%d tracked_open=%d\n",
                       running.load(std::memory_order_relaxed) ? 1 : 0,
                       listenSocket >= 0 ? 1 : 0, clientSocket >= 0 ? 1 : 0,
                       socketCount.load(std::memory_order_relaxed));
            lastStatsMs = now;
        }
        const uint32_t runtime = now - startedAtMs.load(std::memory_order_relaxed);
        const uint32_t idle = now - lastActivityMs.load(std::memory_order_relaxed);
        if (runtime >= kMaximumRuntimeMs) {
            ESP_LOGI(kTag, "automatic shutdown: maximum runtime reached");
            break;
        }
        if (idle >= kIdleTimeoutMs) {
            ESP_LOGI(kTag, "automatic shutdown: no debug activity for %u seconds",
                     kIdleTimeoutMs / 1000);
            break;
        }

        if (AcceptReady(listenSocket)) {
            const int newClient = AcceptClient(listenSocket);
            if (newClient >= 0) {
                if (clientSocket >= 0) {
                    CloseClient(clientSocket, "replaced by a newer debug client");
                }
                clientSocket = newClient;
                firstQueuedPayloadReported = false;
                MarkActivity();
            }
        }

        if (clientSocket < 0) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listenSocket, &readSet);
            timeval timeout{0, kSelectTimeoutMs * 1000};
            const int ready = select(listenSocket + 1, &readSet, nullptr, nullptr, &timeout);
            if (ready < 0) {
                const int error = errno;
                ESP_LOGE(kTag, "select(listener wait) failed, errno=%d (%s)",
                         error, strerror(error));
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (ready > 0 && FD_ISSET(listenSocket, &readSet)) {
                const int newClient = AcceptClient(listenSocket);
                if (newClient >= 0) {
                    clientSocket = newClient;
                    firstQueuedPayloadReported = false;
                    MarkActivity();
                }
            }
        } else {
            char probe;
            const int probeResult = recv(clientSocket, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
            if (probeResult == 0) {
                CloseClient(clientSocket, "peer closed connection");
                continue;
            }
            if (probeResult < 0 && !IsWouldBlock(errno)) {
                const int error = errno;
                CloseClient(clientSocket, "recv probe error");
                ESP_LOGW(kTag, "recv probe errno=%d (%s)", error, strerror(error));
                continue;
            }

            uint8_t pending[kChunkSize];
            const size_t pendingLength = Dequeue(pending, sizeof(pending));
            if (pendingLength > 0) {
                const int sent = send(clientSocket, pending, pendingLength, MSG_DONTWAIT);
                if (sent > 0) {
                    MarkActivity();
                    if (!firstQueuedPayloadReported) {
                        UsbOnlyLog("[WifiLogServer] first queued log payload sent bytes=%d fd=%d\n",
                                   sent, clientSocket);
                        firstQueuedPayloadReported = true;
                    }
                    if (static_cast<size_t>(sent) < pendingLength) {
                        Enqueue(reinterpret_cast<const char*>(pending + sent),
                                pendingLength - static_cast<size_t>(sent));
                    }
                } else if (sent == 0 || !IsWouldBlock(errno)) {
                    const int error = errno;
                    CloseClient(clientSocket, "log send failed");
                    ESP_LOGW(kTag, "log send result=%d errno=%d (%s)",
                             sent, error, strerror(error));
                    Enqueue(reinterpret_cast<const char*>(pending), pendingLength);
                } else {
                    Enqueue(reinterpret_cast<const char*>(pending), pendingLength);
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
    }

cleanup:
    mirrorEnabled.store(false, std::memory_order_relaxed);
    CloseClient(clientSocket, stopRequested.load() ? "manual stop" : "server shutdown");
    CloseTrackedSocket(listenSocket, "server shutdown");
    ESP_LOGI(kTag, "TCP log server stopped; tracked_open=%d",
             socketCount.load(std::memory_order_relaxed));

    {
        std::lock_guard<std::mutex> lock(taskMutex);
        running.store(false, std::memory_order_relaxed);
        serverTaskHandle = nullptr;
        stopRequested.store(false, std::memory_order_relaxed);
    }
    vTaskDelete(nullptr);
}
}  // namespace

bool Start() {
    std::lock_guard<std::mutex> lock(taskMutex);
    if (running.load(std::memory_order_relaxed)) {
        MarkActivity();
        ESP_LOGI(kTag, "debug service already running; idle timeout renewed");
        return true;
    }

    if (!hookInstalled) {
        originalVprintf = esp_log_set_vprintf(TeeVprintf);
        hookInstalled = true;
    }

    ClearQueue();
    stopRequested.store(false, std::memory_order_relaxed);
    startedAtMs.store(NowMs(), std::memory_order_relaxed);
    lastActivityMs.store(startedAtMs.load(std::memory_order_relaxed), std::memory_order_relaxed);
    mirrorEnabled.store(true, std::memory_order_relaxed);
    running.store(true, std::memory_order_relaxed);

    const BaseType_t result = xTaskCreate(
        LogServerTask, "wifi_log_server", 6144, nullptr, 3, &serverTaskHandle);
    if (result != pdPASS) {
        running.store(false, std::memory_order_relaxed);
        mirrorEnabled.store(false, std::memory_order_relaxed);
        serverTaskHandle = nullptr;
        ESP_LOGE(kTag, "failed to create TCP log task");
        return false;
    }

    static constexpr char startup[] =
        "\r\n[NETLOG] On-demand log mirror enabled on TCP port 2323\r\n";
    Enqueue(startup, sizeof(startup) - 1);
    ESP_LOGI(kTag, "on-demand TCP log task created");
    return true;
}

bool Stop() {
    std::lock_guard<std::mutex> lock(taskMutex);
    if (!running.load(std::memory_order_relaxed)) {
        mirrorEnabled.store(false, std::memory_order_relaxed);
        return true;
    }
    // Never wait on the Application/MCP task: it also services the voice/audio event loop.
    // The socket-owning worker notices this request on its next <=100 ms poll and closes
    // both descriptors itself.
    stopRequested.store(true, std::memory_order_relaxed);
    mirrorEnabled.store(false, std::memory_order_relaxed);
    ESP_LOGI(kTag, "manual shutdown requested");
    return true;
}

bool IsRunning() {
    return running.load(std::memory_order_relaxed);
}

bool IsStopping() {
    return stopRequested.load(std::memory_order_relaxed);
}

int GetSocketCount() {
    return socketCount.load(std::memory_order_relaxed);
}

}  // namespace WifiLogServer
