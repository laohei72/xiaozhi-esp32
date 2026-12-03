#include "music_library_client.h"

#include <cmath>
#include <memory>
#include <new>
#include <utility>
#include <unordered_set>

#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_log.h>

namespace {
constexpr char TAG[] = "MusicLibrary";
constexpr char kLibraryPath[] = "/api/v1/songs";
constexpr size_t kMaxLibraryJsonBytes = 32 * 1024;
constexpr size_t kMaxSongCount = 128;
constexpr int kHttpTimeoutMs = 5000;
constexpr int kHttpBufferSize = 1024;

std::string BuildLibraryUrl(const std::string& base_url) {
    if (base_url.empty()) {
        return {};
    }
    const size_t end = base_url.find_first_of("?#");
    const std::string clean_base = base_url.substr(0, end);
    if (clean_base.empty()) {
        return {};
    }
    if (clean_base.back() == '/') {
        return clean_base.substr(0, clean_base.size() - 1) + kLibraryPath;
    }
    return clean_base + kLibraryPath;
}

bool ReadString(const cJSON* object, const char* key, std::string& value,
                size_t max_length) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr ||
        item->valuestring[0] == '\0') {
        return false;
    }
    value = item->valuestring;
    return value.size() <= max_length;
}

bool ReadUnsignedInteger(const cJSON* object, const char* key, uint64_t max_value,
                         uint64_t& value) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
        item->valuedouble < 0 || std::floor(item->valuedouble) != item->valuedouble ||
        item->valuedouble > static_cast<double>(max_value)) {
        return false;
    }
    value = static_cast<uint64_t>(item->valuedouble);
    return true;
}

bool ParseLibrary(const char* json, std::vector<MusicPlayer::Track>& songs,
                  std::string& error) {
    cJSON* root = cJSON_Parse(json);
    if (root == nullptr || !cJSON_IsObject(root)) {
        if (root != nullptr) {
            cJSON_Delete(root);
        }
        error = "歌曲列表 JSON 格式无效";
        return false;
    }

    bool valid = false;
    do {
        uint64_t version = 0;
        if (!ReadUnsignedInteger(root, "version", 1, version) || version != 1) {
            error = "不支持的歌曲列表版本";
            break;
        }

        const cJSON* format = cJSON_GetObjectItemCaseSensitive(root, "format");
        std::string codec;
        uint64_t sample_rate = 0;
        uint64_t channels = 0;
        if (!cJSON_IsObject(format) || !ReadString(format, "codec", codec, 32) ||
            codec != "pcm_s16le" ||
            !ReadUnsignedInteger(format, "sample_rate", 24000, sample_rate) ||
            sample_rate != MusicPlayer::kSampleRate ||
            !ReadUnsignedInteger(format, "channels", 1, channels) ||
            channels != MusicPlayer::kChannels) {
            error = "服务器音频格式不匹配，要求 24kHz 单声道 pcm_s16le";
            break;
        }

        const cJSON* array = cJSON_GetObjectItemCaseSensitive(root, "songs");
        if (!cJSON_IsArray(array) || cJSON_GetArraySize(array) > kMaxSongCount) {
            error = "歌曲列表缺失或歌曲数量超过限制";
            break;
        }

        std::vector<MusicPlayer::Track> parsed;
        std::unordered_set<std::string> ids;
        const int count = cJSON_GetArraySize(array);
        parsed.reserve(static_cast<size_t>(count));
        bool songs_valid = true;

        for (int i = 0; i < count; ++i) {
            const cJSON* item = cJSON_GetArrayItem(array, i);
            MusicPlayer::Track track;
            uint64_t size_bytes = 0;
            uint64_t duration_ms = 0;
            if (!cJSON_IsObject(item) ||
                !ReadString(item, "id", track.id, 96) ||
                !ReadString(item, "title", track.title, 192) ||
                !ReadString(item, "audio_url", track.audio_url, 512) ||
                !ReadUnsignedInteger(item, "size_bytes", UINT32_MAX * 1024ULL,
                                     size_bytes) ||
                size_bytes == 0 || (size_bytes & 1U) != 0 ||
                !ReadUnsignedInteger(item, "duration_ms", UINT32_MAX, duration_ms) ||
                duration_ms == 0 || !ids.insert(track.id).second) {
                songs_valid = false;
                break;
            }
            track.size_bytes = size_bytes;
            track.duration_ms = static_cast<uint32_t>(duration_ms);
            parsed.emplace_back(std::move(track));
        }

        if (!songs_valid) {
            error = "歌曲元数据无效，或存在重复 ID";
            break;
        }

        songs = std::move(parsed);
        valid = true;
    } while (false);

    cJSON_Delete(root);
    return valid;
}
}  // namespace

bool MusicLibraryClient::FetchAsync(const std::string& server_base_url,
                                    FetchCallback callback) {
    if (server_base_url.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (fetching_) {
        return false;
    }

    server_base_url_ = server_base_url;
    callback_ = std::move(callback);
    fetching_ = true;
    if (xTaskCreate(WorkerEntry, "music_library", kWorkerStackSize, this,
                    kWorkerPriority, nullptr) != pdPASS) {
        fetching_ = false;
        callback_ = nullptr;
        ESP_LOGE(TAG, "Failed to create music-library worker task");
        return false;
    }
    return true;
}

bool MusicLibraryClient::IsFetching() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fetching_;
}

std::vector<MusicPlayer::Track> MusicLibraryClient::GetSongs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return songs_;
}

void MusicLibraryClient::WorkerEntry(void* arg) {
    auto* client = static_cast<MusicLibraryClient*>(arg);
    client->WorkerTask();
    vTaskDelete(nullptr);
}

void MusicLibraryClient::WorkerTask() {
    std::string base_url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        base_url = server_base_url_;
    }

    std::vector<MusicPlayer::Track> fetched_songs;
    std::string error;
    const bool success = DownloadAndParse(base_url, fetched_songs, error);

    FetchCallback callback;
    std::vector<MusicPlayer::Track> callback_songs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (success) {
            songs_ = std::move(fetched_songs);
        }
        callback_songs = songs_;
        callback = std::move(callback_);
        callback_ = nullptr;
        fetching_ = false;
    }

    if (!success) {
        ESP_LOGW(TAG, "Music-library refresh failed: %s", error.c_str());
    } else {
        ESP_LOGI(TAG, "Loaded %u song(s)", static_cast<unsigned>(callback_songs.size()));
    }
    if (callback) {
        // Worker context: callers must schedule Application work onto the main task.
        callback(success, callback_songs, error);
    }
}

bool MusicLibraryClient::DownloadAndParse(const std::string& server_base_url,
                                          std::vector<MusicPlayer::Track>& songs,
                                          std::string& error) {
    const std::string url = BuildLibraryUrl(server_base_url);
    if (url.empty()) {
        error = "音乐服务器地址无效";
        return false;
    }

    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.timeout_ms = kHttpTimeoutMs;
    config.buffer_size = kHttpBufferSize;
    config.disable_auto_redirect = true;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        error = "无法创建 HTTP 客户端";
        return false;
    }

    bool success = false;
    if (esp_http_client_open(client, 0) != ESP_OK) {
        error = "无法连接音乐服务器";
    } else {
        const int64_t content_length = esp_http_client_fetch_headers(client);
        const int status_code = esp_http_client_get_status_code(client);
        if (status_code != 200) {
            error = "音乐服务器返回 HTTP " + std::to_string(status_code);
        } else if (content_length <= 0 ||
                   static_cast<uint64_t>(content_length) > kMaxLibraryJsonBytes) {
            error = "歌曲列表响应长度无效或超过 32KB";
        } else {
            const size_t expected = static_cast<size_t>(content_length);
            std::unique_ptr<char[]> body(new (std::nothrow) char[expected + 1]);
            if (!body) {
                error = "歌曲列表内存不足";
            } else {
                size_t received = 0;
                while (received < expected) {
                    const int count = esp_http_client_read(
                        client, body.get() + received,
                        static_cast<int>(expected - received));
                    if (count <= 0) {
                        break;
                    }
                    received += static_cast<size_t>(count);
                }

                if (received != expected) {
                    error = "歌曲列表响应未完整接收";
                } else {
                    body[expected] = '\0';
                    success = ParseLibrary(body.get(), songs, error);
                }
            }
        }
        esp_http_client_close(client);
    }

    esp_http_client_cleanup(client);
    return success;
}
