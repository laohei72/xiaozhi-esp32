#include "reminder_storage.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_littlefs.h>

#include <unistd.h>

namespace ReminderStorage {
namespace {

constexpr char kTag[] = "ReminderStorage";
constexpr char kPartitionLabel[] = "reminders";
constexpr char kMountPath[] = "/reminders";
constexpr char kDataPath[] = "/reminders/tasks.json";
constexpr char kTempPath[] = "/reminders/tasks.tmp";
constexpr char kMusicHistoryPath[] = "/reminders/music_history.json";
constexpr char kMusicHistoryTempPath[] = "/reminders/music_history.tmp";
constexpr size_t kMaxFileBytes = 64 * 1024;

bool g_ready = false;

bool IsBlankPartition(const esp_partition_t* partition) {
    if (partition == nullptr) return false;

    static uint8_t buffer[1024];
    for (size_t offset = 0; offset < partition->size; offset += sizeof(buffer)) {
        const size_t count = (partition->size - offset < sizeof(buffer))
                                 ? partition->size - offset
                                 : sizeof(buffer);
        if (esp_partition_read(partition, offset, buffer, count) != ESP_OK) {
            ESP_LOGE(kTag, "Failed to inspect the reminders partition");
            return false;
        }
        for (size_t i = 0; i < count; ++i) {
            if (buffer[i] != 0xFF) return false;
        }
    }
    return true;
}

bool ReadPath(const char* path, std::string& data, bool& not_found) {
    not_found = false;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        not_found = (errno == ENOENT);
        if (!not_found) {
            ESP_LOGE(kTag, "Cannot open %s: errno=%d", path, errno);
        }
        return false;
    }

    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        ESP_LOGE(kTag, "Cannot seek %s", path);
        return false;
    }
    const long length = std::ftell(file);
    if (length < 0 || static_cast<size_t>(length) > kMaxFileBytes) {
        std::fclose(file);
        ESP_LOGE(kTag, "Invalid file size for %s: %ld", path, length);
        return false;
    }
    if (std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        ESP_LOGE(kTag, "Cannot rewind %s", path);
        return false;
    }

    std::string candidate(static_cast<size_t>(length), '\0');
    const size_t read = candidate.empty() ? 0 : std::fread(candidate.data(), 1, candidate.size(), file);
    const bool failed = read != candidate.size() || std::ferror(file);
    const int close_result = std::fclose(file);
    if (failed || close_result != 0) {
        ESP_LOGE(kTag, "Short read or close failure for %s", path);
        return false;
    }

    data.swap(candidate);
    return true;
}

}  // namespace

bool Initialize() {
    if (g_ready) return true;

    const esp_partition_t* partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY,
                                 kPartitionLabel);
    if (partition == nullptr) {
        ESP_LOGW(kTag, "LittleFS partition '%s' is not present", kPartitionLabel);
        return false;
    }

    // Only an entirely erased partition is eligible for first-use formatting.
    // A damaged or incompatible non-blank filesystem must remain recoverable.
    const bool blank = IsBlankPartition(partition);
    esp_vfs_littlefs_conf_t config = {};
    config.base_path = kMountPath;
    config.partition_label = kPartitionLabel;
    config.format_if_mount_failed = blank;
    config.dont_mount = false;

    const esp_err_t err = esp_vfs_littlefs_register(&config);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "LittleFS mount failed: %s (blank=%s)",
                 esp_err_to_name(err), blank ? "yes" : "no");
        return false;
    }

    g_ready = true;
    size_t total = 0;
    size_t used = 0;
    if (esp_littlefs_info(kPartitionLabel, &total, &used) == ESP_OK) {
        ESP_LOGI(kTag, "LittleFS ready: total=%u used=%u",
                 static_cast<unsigned>(total), static_cast<unsigned>(used));
    } else {
        ESP_LOGW(kTag, "LittleFS mounted, but filesystem statistics are unavailable");
    }
    return true;
}

bool IsReady() { return g_ready; }

bool Read(std::string& data, bool& not_found) {
    if (!g_ready) {
        not_found = false;
        return false;
    }
    if (ReadPath(kDataPath, data, not_found)) return true;

    // A temp file may be the only intact copy after an interrupted write or
    // filesystem-level damage. The caller must validate its JSON before promotion.
    const bool primary_missing = not_found;
    bool temp_not_found = false;
    if (ReadPath(kTempPath, data, temp_not_found)) {
        not_found = true;  // Caller must promote the recovered copy over the primary path.
        ESP_LOGW(kTag, "Found a pending reminder file; attempting validated recovery");
        return true;
    }

    // Preserve the distinction between an absent primary file and an I/O error.
    // In either case, never report an empty store unless both paths are absent.
    not_found = primary_missing && temp_not_found;
    return false;
}

bool ReadMusicHistory(std::string& data, bool& not_found) {
    if (!g_ready) {
        not_found = false;
        return false;
    }
    if (ReadPath(kMusicHistoryPath, data, not_found)) return true;

    const bool primary_missing = not_found;
    bool temp_not_found = false;
    if (ReadPath(kMusicHistoryTempPath, data, temp_not_found)) {
        not_found = true;
        ESP_LOGW(kTag, "Found a pending music history file; attempting validated recovery");
        return true;
    }
    not_found = primary_missing && temp_not_found;
    return false;
}

bool WriteMusicHistoryAtomically(const std::string& data) {
    if (!g_ready || data.size() > kMaxFileBytes) {
        ESP_LOGE(kTag, "Storage unavailable or music history JSON exceeds %u bytes",
                 static_cast<unsigned>(kMaxFileBytes));
        return false;
    }

    FILE* file = std::fopen(kMusicHistoryTempPath, "wb");
    if (file == nullptr) {
        ESP_LOGE(kTag, "Cannot open temporary music history file: errno=%d", errno);
        return false;
    }
    const size_t written = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
    bool ok = written == data.size() && std::fflush(file) == 0;
    if (ok && fsync(fileno(file)) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    if (!ok) {
        ESP_LOGE(kTag, "Failed writing temporary music history file");
        std::remove(kMusicHistoryTempPath);
        return false;
    }

    std::string verified;
    bool temp_missing = false;
    if (!ReadPath(kMusicHistoryTempPath, verified, temp_missing) || verified != data) {
        ESP_LOGE(kTag, "Temporary music history file failed read-back verification");
        std::remove(kMusicHistoryTempPath);
        return false;
    }
    if (std::rename(kMusicHistoryTempPath, kMusicHistoryPath) != 0) {
        ESP_LOGE(kTag, "Failed to promote music history file: errno=%d", errno);
        std::remove(kMusicHistoryTempPath);
        return false;
    }
    return true;
}

bool WriteAtomically(const std::string& data) {
    if (!g_ready || data.size() > kMaxFileBytes) {
        ESP_LOGE(kTag, "Storage unavailable or reminder JSON exceeds %u bytes",
                 static_cast<unsigned>(kMaxFileBytes));
        return false;
    }

    FILE* file = std::fopen(kTempPath, "wb");
    if (file == nullptr) {
        ESP_LOGE(kTag, "Cannot open temporary reminder file: errno=%d", errno);
        return false;
    }

    const size_t written = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
    bool ok = written == data.size() && std::fflush(file) == 0;
    if (ok && fsync(fileno(file)) != 0) ok = false;
    if (std::fclose(file) != 0) ok = false;
    if (!ok) {
        ESP_LOGE(kTag, "Failed writing temporary reminder file");
        std::remove(kTempPath);
        return false;
    }

    std::string verified;
    bool temp_missing = false;
    if (!ReadPath(kTempPath, verified, temp_missing) || verified != data) {
        ESP_LOGE(kTag, "Temporary reminder file failed read-back verification");
        std::remove(kTempPath);
        return false;
    }

    // LittleFS rename is an atomic metadata operation. Do not unlink the old
    // primary first: if rename fails, the previous valid file remains in place.
    if (std::rename(kTempPath, kDataPath) != 0) {
        ESP_LOGE(kTag, "Failed to promote reminder file: errno=%d", errno);
        std::remove(kTempPath);
        return false;
    }
    return true;
}

}  // namespace ReminderStorage
