#ifndef MUSIC_LIBRARY_CLIENT_H_
#define MUSIC_LIBRARY_CLIENT_H_

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "music_player.h"

/**
 * Fetches and validates the versioned music-library JSON from the home LAN server.
 *
 * Network and JSON work run on a dedicated worker task. The completion callback runs
 * in that worker's context; callers must schedule Application/UI changes onto the
 * Application main task. A failed refresh never replaces the last valid song list.
 */
class MusicLibraryClient {
public:
    using FetchCallback = std::function<void(
        bool success, const std::vector<MusicPlayer::Track>& songs, const std::string& error)>;

    MusicLibraryClient() = default;
    ~MusicLibraryClient() = default;

    MusicLibraryClient(const MusicLibraryClient&) = delete;
    MusicLibraryClient& operator=(const MusicLibraryClient&) = delete;

    // Starts GET {server_base_url}/api/v1/songs asynchronously.
    // Returns false if a refresh is already running or the worker cannot be created.
    bool FetchAsync(const std::string& server_base_url, FetchCallback callback);

    bool IsFetching() const;
    std::vector<MusicPlayer::Track> GetSongs() const;

private:
    static constexpr uint32_t kWorkerStackSize = 6144;
    static constexpr UBaseType_t kWorkerPriority = 2;

    mutable std::mutex mutex_;
    bool fetching_ = false;
    std::string server_base_url_;
    FetchCallback callback_;
    std::vector<MusicPlayer::Track> songs_;

    static void WorkerEntry(void* arg);
    void WorkerTask();
    static bool DownloadAndParse(const std::string& server_base_url,
                                 std::vector<MusicPlayer::Track>& songs,
                                 std::string& error);
};

#endif  // MUSIC_LIBRARY_CLIENT_H_
