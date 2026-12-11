#ifndef DFPLAYER_CONTROLLER_H_
#define DFPLAYER_CONTROLLER_H_

#include <cstdint>
#include <array>
#include <string>
#include <mutex>

#include <driver/gpio.h>
#include <driver/uart.h>

class DFPlayerController {
public:
    static DFPlayerController& GetInstance();
    bool Initialize();

    std::string Play(uint16_t track);
    std::string PlayFolder(uint8_t folder, uint8_t track);
    std::string QueryFolderCount();
    std::string QueryFolderTrackCount(uint8_t folder);
    std::string TogglePlayPause();
    std::string Pause();
    std::string Resume();
    std::string Stop();
    std::string Next();
    std::string Previous();
    std::string SetVolume(int volume);
    std::string Sleep();
    std::string Wake();
    std::string Status();

private:
    DFPlayerController() = default;

    bool SendCommandLocked(uint8_t command, uint16_t parameter, bool feedback = false);
    bool QueryLocked(uint8_t command, uint16_t& value, uint16_t parameter = 0, bool* folder_not_found = nullptr);
    bool ReadFrameLocked(uint8_t expected_command, const std::array<uint8_t, 10>& transmitted_frame, uint16_t& value, uint32_t timeout_ms, bool* folder_not_found = nullptr);
    int CheckCardLocked();
    std::string ResultLocked(const char* status, bool confirmed, const char* message,
                             const char* code = nullptr) const;
    bool ReadyLocked() const;

    std::timed_mutex mutex_;
    bool initialized_ = false;
    bool sleeping_ = false;
    bool tf_card_present_ = false;
    bool busy_pin_configured_ = false;
    int volume_ = 15;
    int last_player_state_ = -1;
    int last_device_count_ = -1;
    std::string last_command_ = "none";
    std::string last_status_ = "not_initialized";
    bool last_confirmed_ = false;
    int current_track_ = 0;
    int current_folder_ = -1;  // -1=unknown after boot, 0=root directory, 1-99=numbered TF-card folder
    int playback_state_ = -1;  // 0=stopped, 1=playing, 2=paused, -1=unknown
};

#endif
