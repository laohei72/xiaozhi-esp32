#include "wifi_log_server.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <esp_log.h>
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

uint8_t logQueue[kQueueCapacity];
size_t queueHead = 0;
size_t queueTail = 0;
size_t queueCount = 0;
portMUX_TYPE queueMux = portMUX_INITIALIZER_UNLOCKED;
vprintf_like_t originalVprintf = nullptr;
bool started = false;
bool hookInstalled = false;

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

int TeeVprintf(const char* format, va_list args) {
    va_list outputArgs;
    va_copy(outputArgs, args);
    const int outputResult = originalVprintf != nullptr
        ? originalVprintf(format, outputArgs)
        : vprintf(format, outputArgs);
    va_end(outputArgs);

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

void CloseClient(int& clientSocket, const char* reason) {
    if (clientSocket >= 0) {
        ESP_LOGW(kTag, "TCP client disconnected: %s", reason);
        shutdown(clientSocket, SHUT_RDWR);
        close(clientSocket);
        clientSocket = -1;
    }
}

void LogServerTask(void*) {
    int listenSocket = -1;
    while (listenSocket < 0) {
        listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
        if (listenSocket < 0) {
            ESP_LOGE(kTag, "socket() failed, errno=%d; retrying", errno);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        int reuse = 1;
        setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kPort);
        address.sin_addr.s_addr = htonl(INADDR_ANY);

        if (bind(listenSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
            const int error = errno;
            ESP_LOGE(kTag, "bind(port %d) failed, errno=%d; retrying", kPort, error);
            close(listenSocket);
            listenSocket = -1;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (listen(listenSocket, 1) != 0) {
            const int error = errno;
            ESP_LOGE(kTag, "listen(port %d) failed, errno=%d; retrying", kPort, error);
            close(listenSocket);
            listenSocket = -1;
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
    }

    ESP_LOGI(kTag, "TCP log server LISTENING on 0.0.0.0:%d", kPort);

    int clientSocket = -1;
    uint8_t pending[kChunkSize];
    size_t pendingLength = 0;
    size_t pendingOffset = 0;

    while (true) {
        if (clientSocket < 0) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(listenSocket, &readSet);
            timeval timeout{1, 0};
            const int ready = select(listenSocket + 1, &readSet, nullptr, nullptr, &timeout);
            if (ready < 0) {
                ESP_LOGE(kTag, "select() failed, errno=%d", errno);
                vTaskDelay(pdMS_TO_TICKS(250));
                continue;
            }
            if (ready == 0 || !FD_ISSET(listenSocket, &readSet)) continue;

            sockaddr_in peer{};
            socklen_t peerLength = sizeof(peer);
            clientSocket = accept(listenSocket, reinterpret_cast<sockaddr*>(&peer), &peerLength);
            if (clientSocket < 0) {
                ESP_LOGE(kTag, "accept() failed, errno=%d", errno);
                continue;
            }

            timeval sendTimeout{1, 0};
            setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
            int noDelay = 1;
            setsockopt(clientSocket, IPPROTO_TCP, TCP_NODELAY, &noDelay, sizeof(noDelay));

            char peerIp[INET_ADDRSTRLEN] = {};
            inet_ntoa_r(peer.sin_addr, peerIp, sizeof(peerIp));
            ESP_LOGI(kTag, "TCP client CONNECTED from %s:%u",
                     peerIp, static_cast<unsigned>(ntohs(peer.sin_port)));

            // Send a diagnostic banner immediately. This distinguishes an accept/send
            // problem from a log-hook/queue problem without waiting for another log event.
            static constexpr char banner[] =
                "\r\n[NETLOG] Xiaozhi TCP log stream connected on port 2323\r\n";
            const int bannerSent = send(clientSocket, banner, sizeof(banner) - 1, 0);
            if (bannerSent < 0) {
                ESP_LOGE(kTag, "initial banner send failed, errno=%d", errno);
                CloseClient(clientSocket, "initial banner send failed");
                continue;
            }
            if (static_cast<size_t>(bannerSent) < sizeof(banner) - 1) {
                Enqueue(banner + bannerSent, sizeof(banner) - 1 - static_cast<size_t>(bannerSent));
            }
        }

        char probe;
        const int probeResult = recv(clientSocket, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
        if (probeResult == 0) {
            CloseClient(clientSocket, "peer closed connection");
            continue;
        }
        if (probeResult < 0 && !IsWouldBlock(errno)) {
            const int error = errno;
            CloseClient(clientSocket, "recv probe error");
            ESP_LOGW(kTag, "recv probe errno=%d", error);
            continue;
        }

        if (pendingOffset >= pendingLength) {
            pendingLength = Dequeue(pending, sizeof(pending));
            pendingOffset = 0;
        }

        if (pendingOffset < pendingLength) {
            const int sent = send(clientSocket, pending + pendingOffset,
                                  pendingLength - pendingOffset, MSG_DONTWAIT);
            if (sent > 0) {
                pendingOffset += static_cast<size_t>(sent);
            } else if (sent == 0 || !IsWouldBlock(errno)) {
                const int error = errno;
                CloseClient(clientSocket, "log send failed");
                ESP_LOGW(kTag, "log send result=%d errno=%d", sent, error);
                // Keep the unsent suffix for the next client.
            } else {
                // Avoid a tight CPU loop when the peer's receive window is full.
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}
}  // namespace

bool Install() {
    if (hookInstalled) return true;
    originalVprintf = esp_log_set_vprintf(TeeVprintf);
    hookInstalled = true;
    return true;
}

bool Start() {
    if (started) return true;
    Install();

    const BaseType_t result = xTaskCreate(
        LogServerTask, "wifi_log_server", 6144, nullptr, 3, nullptr);
    if (result != pdPASS) {
        ESP_LOGE(kTag, "failed to create TCP log task");
        return false;
    }

    started = true;
    ESP_LOGI(kTag, "TCP log task created; waiting for listener startup");
    static constexpr char startup[] =
        "\r\n[NETLOG] Log mirror enabled on TCP port 2323\r\n";
    Enqueue(startup, sizeof(startup) - 1);
    return true;
}
}  // namespace WifiLogServer
