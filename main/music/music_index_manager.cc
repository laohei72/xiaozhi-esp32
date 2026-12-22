#include "music_index_manager.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include <unistd.h>

#include <esp_log.h>
#include <cJSON.h>

#include "reminder/reminder_storage.h"

namespace MusicIndexManager {
namespace {

constexpr char kTag[] = "MusicIndex";
constexpr char kIndexPath[] = "/reminders/song_index.json";
constexpr char kUploadTempPath[] = "/reminders/song_index.upload.tmp";
constexpr size_t kMaxIndexBytes = 128 * 1024;
constexpr size_t kMaxSongs = 2048;
constexpr size_t kMaxTitleBytes = 256;
constexpr size_t kMaxFolderNameBytes = 64;
constexpr size_t kMaxFilenameBytes = 512;

struct Song {
    int folder = 0;
    int track = 0;
    std::string folder_name;
    std::string name;
    std::string filename;
};

std::mutex g_mutex;
std::vector<Song> g_songs;
FILE* g_upload_file = nullptr;
size_t g_upload_bytes = 0;
bool g_initialized = false;

std::string LowerAscii(std::string value) {
    for (char& ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x80) ch = static_cast<char>(std::tolower(c));
    }
    return value;
}

bool ReadFile(const char* path, std::string& data, bool& not_found) {
    not_found = false;
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) {
        not_found = (errno == ENOENT);
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return false;
    }
    const long length = std::ftell(file);
    if (length <= 0 || static_cast<size_t>(length) > kMaxIndexBytes) {
        std::fclose(file);
        return false;
    }
    if (std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }
    std::string candidate(static_cast<size_t>(length), '\0');
    const size_t count = std::fread(candidate.data(), 1, candidate.size(), file);
    const bool failed = count != candidate.size() || std::ferror(file);
    const int close_result = std::fclose(file);
    if (failed || close_result != 0) return false;
    data.swap(candidate);
    return true;
}

bool GetInteger(const cJSON* object, const char* key, int& value) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(item) || item->valuedouble != static_cast<double>(item->valueint)) {
        return false;
    }
    value = item->valueint;
    return true;
}

bool GetString(const cJSON* object, const char* key, std::string& value, size_t max_bytes) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(item) || item->valuestring == nullptr) return false;
    value = item->valuestring;
    return !value.empty() && value.size() <= max_bytes;
}

bool ParseAndValidate(const std::string& json, std::vector<Song>& songs, std::string& error) {
    if (json.empty() || json.size() > kMaxIndexBytes) {
        error = "索引文件为空或超过128 KB限制";
        return false;
    }

    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr || !cJSON_IsObject(root)) {
        if (root != nullptr) cJSON_Delete(root);
        error = "JSON格式无效";
        return false;
    }

    int version = 0;
    int declared_count = 0;
    const cJSON* array = cJSON_GetObjectItemCaseSensitive(root, "songs");
    if (!GetInteger(root, "version", version) || version != 1 ||
        !GetInteger(root, "song_count", declared_count) ||
        !cJSON_IsArray(array)) {
        cJSON_Delete(root);
        error = "索引版本、song_count或songs字段无效";
        return false;
    }

    const int actual_count = cJSON_GetArraySize(array);
    if (actual_count <= 0 || actual_count > static_cast<int>(kMaxSongs) ||
        declared_count != actual_count) {
        cJSON_Delete(root);
        error = "歌曲数量不匹配，或超过2048首上限";
        return false;
    }

    std::vector<Song> parsed;
    parsed.reserve(static_cast<size_t>(actual_count));
    std::set<std::pair<int, int>> seen_tracks;
    std::map<int, std::string> folder_names;

    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, array) {
        Song song;
        if (!GetInteger(item, "folder", song.folder) ||
            !GetInteger(item, "track", song.track) ||
            !GetString(item, "folder_name", song.folder_name, kMaxFolderNameBytes) ||
            !GetString(item, "name", song.name, kMaxTitleBytes) ||
            !GetString(item, "filename", song.filename, kMaxFilenameBytes)) {
            cJSON_Delete(root);
            error = "歌曲记录缺少字段或字段长度异常";
            return false;
        }
        if (song.folder < 1 || song.folder > 99 || song.track < 1 || song.track > 255) {
            cJSON_Delete(root);
            error = "目录编号必须为1-99，曲目编号必须为1-255";
            return false;
        }
        if (song.folder_name.find_first_of("/\\") != std::string::npos ||
            song.filename.find_first_of("/\\") != std::string::npos) {
            cJSON_Delete(root);
            error = "目录名称或文件名包含路径分隔符";
            return false;
        }

        char expected_prefix[8] = {};
        std::snprintf(expected_prefix, sizeof(expected_prefix), "%03d-", song.track);
        if (song.filename.rfind(expected_prefix, 0) != 0 ||
            song.filename.size() <= 8 ||
            LowerAscii(song.filename.substr(song.filename.size() - 4)) != ".mp3" ||
            song.filename.substr(4, song.filename.size() - 8) != song.name) {
            cJSON_Delete(root);
            error = "文件名与曲目编号不匹配，或扩展名不是MP3";
            return false;
        }

        const auto folder_it = folder_names.find(song.folder);
        if (folder_it != folder_names.end() && folder_it->second != song.folder_name) {
            cJSON_Delete(root);
            error = "同一个目录编号对应了多个目录名称";
            return false;
        }
        folder_names[song.folder] = song.folder_name;

        if (!seen_tracks.emplace(song.folder, song.track).second) {
            cJSON_Delete(root);
            error = "同一目录内存在重复曲目编号";
            return false;
        }
        parsed.push_back(std::move(song));
    }

    cJSON_Delete(root);
    std::sort(parsed.begin(), parsed.end(), [](const Song& a, const Song& b) {
        if (a.folder != b.folder) return a.folder < b.folder;
        return a.track < b.track;
    });
    songs.swap(parsed);
    return true;
}

cJSON* MakeSongJson(const Song& song) {
    cJSON* item = cJSON_CreateObject();
    if (item == nullptr) return nullptr;
    cJSON_AddNumberToObject(item, "folder", song.folder);
    cJSON_AddNumberToObject(item, "track", song.track);
    cJSON_AddStringToObject(item, "folder_name", song.folder_name.c_str());
    cJSON_AddStringToObject(item, "name", song.name.c_str());
    return item;
}

}  // namespace

bool Initialize() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_initialized) return true;
    if (!ReminderStorage::IsReady()) {
        ESP_LOGE(kTag, "LittleFS storage is not ready");
        return false;
    }

    if (g_upload_file != nullptr) {
        std::fclose(g_upload_file);
        g_upload_file = nullptr;
    }
    std::remove(kUploadTempPath);

    std::string json;
    bool not_found = false;
    if (ReadFile(kIndexPath, json, not_found)) {
        std::vector<Song> parsed;
        std::string error;
        if (ParseAndValidate(json, parsed, error)) {
            g_songs.swap(parsed);
            ESP_LOGI(kTag, "Loaded %u TF-card song index entries",
                     static_cast<unsigned>(g_songs.size()));
        } else {
            ESP_LOGE(kTag, "Stored song index is invalid: %s", error.c_str());
        }
    } else if (!not_found) {
        ESP_LOGW(kTag, "No usable stored TF-card song index is available");
    } else {
        ESP_LOGI(kTag, "No TF-card song index imported yet");
    }

    g_initialized = true;
    return true;
}

bool BeginUpload() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!ReminderStorage::IsReady()) return false;
    if (g_upload_file != nullptr) {
        std::fclose(g_upload_file);
        g_upload_file = nullptr;
    }
    std::remove(kUploadTempPath);
    g_upload_file = std::fopen(kUploadTempPath, "wb");
    g_upload_bytes = 0;
    return g_upload_file != nullptr;
}

bool AppendUploadChunk(const char* data, size_t length) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_upload_file == nullptr || data == nullptr ||
        length == 0 || length > kMaxIndexBytes - g_upload_bytes) {
        return false;
    }
    if (std::fwrite(data, 1, length, g_upload_file) != length) return false;
    g_upload_bytes += length;
    return true;
}

bool FinishUpload(size_t& imported_count, std::string& error) {
    std::lock_guard<std::mutex> lock(g_mutex);
    imported_count = 0;
    if (g_upload_file == nullptr) {
        error = "没有正在进行的上传";
        return false;
    }

    bool write_ok = std::fflush(g_upload_file) == 0;
    if (write_ok && fsync(fileno(g_upload_file)) != 0) write_ok = false;
    if (std::fclose(g_upload_file) != 0) write_ok = false;
    g_upload_file = nullptr;

    if (!write_ok || g_upload_bytes == 0 || g_upload_bytes > kMaxIndexBytes) {
        std::remove(kUploadTempPath);
        g_upload_bytes = 0;
        error = "上传数据写入LittleFS失败或文件大小无效";
        return false;
    }

    std::string json;
    bool not_found = false;
    if (!ReadFile(kUploadTempPath, json, not_found)) {
        std::remove(kUploadTempPath);
        g_upload_bytes = 0;
        error = "无法完整读取上传的临时文件";
        return false;
    }

    std::vector<Song> parsed;
    if (!ParseAndValidate(json, parsed, error)) {
        std::remove(kUploadTempPath);
        g_upload_bytes = 0;
        return false;
    }

    if (std::rename(kUploadTempPath, kIndexPath) != 0) {
        std::remove(kUploadTempPath);
        g_upload_bytes = 0;
        error = "校验通过，但替换正式索引文件失败；旧索引保持不变";
        return false;
    }

    g_songs.swap(parsed);
    imported_count = g_songs.size();
    ESP_LOGI(kTag, "Imported %u TF-card song index entries (%u bytes)",
             static_cast<unsigned>(g_songs.size()),
             static_cast<unsigned>(g_upload_bytes));
    g_upload_bytes = 0;
    return true;
}

void AbortUpload() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_upload_file != nullptr) {
        std::fclose(g_upload_file);
        g_upload_file = nullptr;
    }
    std::remove(kUploadTempPath);
    g_upload_bytes = 0;
}

bool GetAllTracks(std::vector<DFPlayerTrackRef>& tracks, std::string& error) {
    std::vector<DFPlayerTrackRef> snapshot;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_initialized) {
            error = "TF卡歌曲索引尚未初始化";
            return false;
        }
        if (g_songs.empty()) {
            error = "TF卡歌曲索引尚未导入，请先通过浏览器上传song_index.json";
            return false;
        }
        snapshot.reserve(g_songs.size());
        for (const Song& song : g_songs) {
            snapshot.push_back({
                static_cast<uint8_t>(song.folder),
                static_cast<uint8_t>(song.track)
            });
        }
    }
    tracks.swap(snapshot);
    return true;
}

bool GetTrackName(uint8_t folder, uint8_t track, std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (!g_initialized) return false;
    const auto it = std::find_if(g_songs.begin(), g_songs.end(),
        [folder, track](const Song& song) {
            return song.folder == folder && song.track == track;
        });
    if (it == g_songs.end()) return false;
    name = it->name;
    return true;
}

bool List(const std::string& query, int offset, int limit,
          std::string& result, std::string& error) {
    if (offset < 0 || limit < 1 || limit > 10 || offset > 100000) {
        error = "offset必须不小于0，limit必须为1到10";
        return false;
    }
    std::vector<Song> matches;
    size_t total = 0;
    const std::string needle = LowerAscii(query);
    const bool searching = !needle.empty();

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_initialized) {
            error = "TF卡歌曲索引尚未初始化";
            return false;
        }
        if (g_songs.empty()) {
            error = "TF卡歌曲索引尚未导入，请先通过浏览器上传song_index.json";
            return false;
        }

        for (const Song& song : g_songs) {
            const std::string title = LowerAscii(song.name);
            const std::string folder = LowerAscii(song.folder_name);
            if (searching && title.find(needle) == std::string::npos &&
                folder.find(needle) == std::string::npos) {
                continue;
            }
            ++total;
            if (searching) {
                if (matches.size() < 5) matches.push_back(song);
            } else if (matches.size() < static_cast<size_t>(offset + limit)) {
                matches.push_back(song);
            }
        }
    }

    const int effective_limit = searching ? 5 : limit;
    const int effective_offset = searching ? 0 : offset;
    if (!searching) {
        const size_t begin = std::min(static_cast<size_t>(offset), matches.size());
        const size_t end = std::min(begin + static_cast<size_t>(limit), matches.size());
        std::vector<Song> page(matches.begin() + begin, matches.begin() + end);
        matches.swap(page);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON* array = cJSON_CreateArray();
    if (root == nullptr || array == nullptr) {
        if (root != nullptr) cJSON_Delete(root);
        if (array != nullptr) cJSON_Delete(array);
        error = "无法分配歌曲查询结果";
        return false;
    }

    cJSON_AddStringToObject(root, "status", "ready");
    cJSON_AddNumberToObject(root, "count", static_cast<double>(total));
    cJSON_AddNumberToObject(root, "offset", effective_offset);
    cJSON_AddNumberToObject(root, "limit", effective_limit);
    cJSON_AddNumberToObject(root, "returned", static_cast<double>(matches.size()));
    const size_t next_offset = static_cast<size_t>(effective_offset) + matches.size();
    cJSON_AddNumberToObject(root, "next_offset", static_cast<double>(next_offset));
    cJSON_AddBoolToObject(root, "has_more", !searching && next_offset < total);
    cJSON_AddBoolToObject(root, "truncated", searching && total > matches.size());
    for (const Song& song : matches) {
        cJSON* item = MakeSongJson(song);
        if (item == nullptr) {
            cJSON_Delete(array);
            cJSON_Delete(root);
            error = "无法分配歌曲条目";
            return false;
        }
        cJSON_AddItemToArray(array, item);
    }
    cJSON_AddItemToObject(root, "songs", array);

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (printed == nullptr) {
        error = "无法生成歌曲查询JSON";
        return false;
    }
    result.assign(printed);
    cJSON_free(printed);
    return true;
}

}  // namespace MusicIndexManager
