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
        // Keep the newest logs when the bounded queue is full.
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
    int outputResult = 0;
    va_list outputArgs;
    va_copy(outputArgs, args);
    if (originalVprintf != nullptr) {
        outputResult = originalVprintf(format, outputArgs);
    } else {
        outputResult = vprintf(format, outputArgs);
    }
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
    size_t count = 0;
    portENTER_CRITICAL(&queueMux);
    count = queueCount < capacity ? queueCount : capacity;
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

void CloseClient(int& clientSocket) {
    if (clientSocket >= 0) {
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
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        int reuse = 1;
        setsockopt(listenSocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(kPort);
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(listenSocket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            listen(listenSocket, 1) != 0) {
            close(listenSocket);
            listenSocket = -1;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    ESP_LOGI("WifiLogServer", "TCP log server listening on port %d", kPort);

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
            if (ready > 0 && FD_ISSET(listenSocket, &readSet)) {
                clientSocket = accept(listenSocket, nullptr, nullptr);
                if (clientSocket >= 0) {
                    int noDelay = 1;
                    setsockopt(clientSocket, IPPROTO_TCP, TCP_NODELAY,
                               &noDelay, sizeof(noDelay));
                    static const char connected[] =
                        "\r\n[NETLOG] Xiaozhi TCP log stream connected on port 2323\r\n";
                    // Queue the connection marker with the logs so it follows the same
                    // partial-write and reconnect handling as every other log byte.
                    Enqueue(connected, sizeof(connected) - 1);
                }
            }
            continue;
        }

        // Detect a peer-initiated close without consuming any client data.
        char probe;
        const int probeResult = recv(clientSocket, &probe, 1, MSG_PEEK | MSG_DONTWAIT);
        if (probeResult == 0 ||
            (probeResult < 0 && !IsWouldBlock(errno))) {
            CloseClient(clientSocket);
            // Do not discard pendingOffset/pendingLength: an interrupted TCP write must
            // resume from the first unsent byte when the next client connects.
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
                CloseClient(clientSocket);
                // Keep the unsent suffix for the next connection.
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
        LogServerTask, "wifi_log_server", 4096, nullptr, 3, nullptr);
    if (result != pdPASS) return false;

    started = true;
    static const char startup[] =
        "\r\n[NETLOG] Log mirror enabled on TCP port 2323\r\n";
    Enqueue(startup, sizeof(startup) - 1);
    return true;
}
}  // namespace WifiLogServer
