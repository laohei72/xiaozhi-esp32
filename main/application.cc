#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "cjson_utils.h"
#include "display.h"
#include "http.h"
#include "mcp_server.h"
#include "mqtt_protocol.h"
#include "reminder/reminder_tools.h"
#include "music/music_tools.h"
#include "music/music_index_http_server.h"
#include "music/music_index_manager.h"
#include "music/wifi_ota_http_server.h"
#include "music/device_management_http_service.h"
#include "wifi_log_server.h"
#include "music/dfplayer_controller.h"
#include "water/water_tools.h"
#include "settings.h"
#include "system_info.h"
#include "build_metadata.h"
#include "text_glyph_payload.h"
#include "websocket_protocol.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_random.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <vector>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <limits>
#include <ctime>
#include <unordered_set>
#include <unordered_map>

#define TAG "Application"

// Temporary reminder-response transport diagnostics; remove this define and guarded logging
// after the server session behavior has been verified.
#define REMINDER_RESPONSE_DIAG 1

namespace {

// Stage-4b self test: a fixed Chinese sentence rendered by Baidu TTS, streamed through the same
// PCM playback path a reminder will use.
constexpr char kPcmTtsSelfTestText[] = "测试一下，这是提醒时间的语音播报。";
// The only format AudioService::BeginPcmPlayback() accepts, and the format the request asks for.
constexpr int kBaiduTtsSampleRate = BaiduTtsSource::kSampleRate;
constexpr int kBaiduTtsChannels = BaiduTtsSource::kChannels;
constexpr char kMusicServerBaseUrl[] = "http://192.168.3.180:8765";

// Credentials are provisioned out of band and only read here: tts_api_key (AK), tts_secret_key
// (SK) and tts_voice (speaker id, "5003" when unset) in the "reminder" NVS namespace.
bool LoadBaiduTtsConfig(BaiduTtsConfig& config) {
    Settings settings("reminder", false);
    config.api_key = settings.GetString("tts_api_key");
    config.secret_key = settings.GetString("tts_secret_key");
    config.voice = settings.GetString("tts_voice", "5003");
    config.cuid = SystemInfo::GetMacAddress();
    return !config.api_key.empty() && !config.secret_key.empty();
}

bool LoadAzureTtsConfig(AzureTtsConfig& config) {
    Settings settings("reminder", false);
    config.key = settings.GetString("azure_speech_key");
    config.region = settings.GetString("azure_speech_region");
    config.voice = settings.GetString("azure_speech_voice", "zh-CN-XiaoxiaoNeural");
    return !config.key.empty() && !config.region.empty();
}

bool IsAzureTtsSelected() {
    Settings settings("reminder", false);
    return settings.GetString("tts_provider", "baidu") == "azure";
}

// One transport per request, created on the worker task that will use it (Http is not documented
// as thread-safe, so it is never shared between the main and the worker task).
std::unique_ptr<Http> CreateBaiduTtsHttp() {
    auto* network = Board::GetInstance().GetNetwork();
    if (network == nullptr) {
        ESP_LOGW(TAG, "No network available for the Baidu TTS request");
        return nullptr;
    }
    return network->CreateHttp(0);
}

// A reminder whose utterance failed or was interrupted is offered again on a later tick instead of
// the next one: the usual cause is a barge-in, and replaying it immediately would talk over the
// user.
constexpr uint64_t kReminderRetryDelayMs = 30 * 1000;
// Keep reminder response listening open indefinitely while the user is silent. Once speech is
// detected, allow the server up to 60 seconds after the last voice activity to process and answer.
// The listening window is reopened after every assistant response, with no turn-count limit.
constexpr uint64_t kReminderResponseProcessingTimeoutMs = 60 * 1000;

// The system clock is kept as UTC Unix time. Reminder schedule fields are local time, so TZ is
// configured separately for localtime_r()/mktime() conversions. The zone comes from the same
// out-of-band "reminder" NVS namespace as the TTS credentials: tz holds a POSIX TZ string,
// "CST-8" (UTC+8) when unset. This also fixes local-time display on the status bar.
void ApplyReminderTimeZone() {
    Settings settings("reminder", false);
    const std::string tz = settings.GetString("tz", "CST-8");
    if (tz.empty()) {
        return;
    }
    if (setenv("TZ", tz.c_str(), 1) != 0) {
        ESP_LOGW(TAG, "Failed to apply the reminder time zone %s", tz.c_str());
        return;
    }
    tzset();
    ESP_LOGI(TAG, "Reminder time zone: %s", tz.c_str());
}

// esp_timer_get_time() in ms, the base every relative reminder deadline uses.
uint64_t NowMonotonicMs() {
    return static_cast<uint64_t>(esp_timer_get_time()) / 1000;
}

int64_t NowUnixSeconds() {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    return now > 1735689600 ? now : 0;
}

}  // namespace

Application::Application()
    : music_player_(audio_service_),
      notify_player_(audio_service_),
      baidu_tts_source_(&LoadBaiduTtsConfig, &CreateBaiduTtsHttp),
      azure_tts_source_(&LoadAzureTtsConfig, &CreateBaiduTtsHttp),
      pcm_tts_player_(audio_service_) {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {.callback =
                                                    [](void* arg) {
                                                        Application* app = (Application*)arg;
                                                        xEventGroupSetBits(app->event_group_,
                                                                           MAIN_EVENT_CLOCK_TICK);
                                                    },
                                                .arg = this,
                                                .dispatch_method = ESP_TIMER_TASK,
                                                .name = "clock_timer",
                                                .skip_unhandled_events = true};
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);

    esp_timer_create_args_t reminder_repeat_args = {
        .callback = [](void* arg) {
            auto* app = static_cast<Application*>(arg);
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_REMINDER_REPEAT);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "reminder_repeat",
        .skip_unhandled_events = true};
    esp_timer_create(&reminder_repeat_args, &reminder_repeat_timer_handle_);
}

Application::~Application() {
    music_player_.Stop();
    pcm_tts_player_.Stop();
    notify_player_.Stop();
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    if (reminder_repeat_timer_handle_ != nullptr) {
        esp_timer_stop(reminder_repeat_timer_handle_);
        esp_timer_delete(reminder_repeat_timer_handle_);
    }
    if (startup_wake_word_hint_timer_ != nullptr) {
        esp_timer_stop(startup_wake_word_hint_timer_);
        esp_timer_delete(startup_wake_word_hint_timer_);
    }
    vEventGroupDelete(event_group_);
}

bool Application::SetDeviceState(DeviceState state) { return state_machine_.TransitionTo(state); }

void Application::Initialize() {
    const esp_app_desc_t* firmware = esp_app_get_description();
    if (firmware != nullptr) {
        char firmware_sha256[65] = {};
        for (size_t i = 0; i < sizeof(firmware->app_elf_sha256); ++i) {
            std::snprintf(firmware_sha256 + i * 2, 3, "%02x", firmware->app_elf_sha256[i]);
        }
        ESP_LOGI("Firmware", "=================================");
        ESP_LOGI("Firmware", "Version: %s", xiaozhiBuildMetadata.version);
        ESP_LOGI("Firmware", "Build date: %.10s", xiaozhiBuildMetadata.build_datetime);
        ESP_LOGI("Firmware", "Build time: %.8s (UTC+8)", xiaozhiBuildMetadata.build_datetime + 11);
        ESP_LOGI("Firmware", "Git commit: %s", xiaozhiBuildMetadata.git_commit);
        ESP_LOGI("Firmware", "Project: %s", firmware->project_name);
        ESP_LOGI("Firmware", "App SHA256: %s", firmware_sha256);
        ESP_LOGI("Firmware", "=================================");
    }

    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    // The time zone has to be applied before the reminders are restored: the next daily/weekly
    // occurrence is computed from local time.
    ApplyReminderTimeZone();
    // Restore the stored reminders before the first clock tick can play one, so a task that expired
    // while the device was off is settled exactly once, at boot.
    reminder_manager_.Init();
    music_history_manager_.Init();
    music_preference_stats_manager_.Init();
    DFPlayerController::GetInstance().SetPlaybackObserver(
        [this](const DFPlayerController::PlaybackEvent& event) {
            MusicPreferenceStatsManager::LocalEvent stats_event =
                MusicPreferenceStatsManager::LocalEvent::kStopped;
            switch (event.type) {
                case DFPlayerController::PlaybackEventType::kStarted:
                    stats_event = MusicPreferenceStatsManager::LocalEvent::kStarted; break;
                case DFPlayerController::PlaybackEventType::kPaused:
                    stats_event = MusicPreferenceStatsManager::LocalEvent::kPaused; break;
                case DFPlayerController::PlaybackEventType::kCompleted:
                    stats_event = MusicPreferenceStatsManager::LocalEvent::kCompleted; break;
                case DFPlayerController::PlaybackEventType::kStopped:
                    stats_event = MusicPreferenceStatsManager::LocalEvent::kStopped; break;
            }
            music_preference_stats_manager_.OnLocalPlaybackEvent(
                stats_event, event.folder, event.track, event.monotonic_ms);
            if (event.type == DFPlayerController::PlaybackEventType::kStarted ||
                event.type == DFPlayerController::PlaybackEventType::kCompleted ||
                event.type == DFPlayerController::PlaybackEventType::kStopped) {
                Schedule([this, event]() {
                    HandleRecommendedLocalEvent(static_cast<int>(event.type),
                                                 event.folder, event.track);
                });
            }
        });

    // Setup the display
    auto display = board.GetDisplay();
    display->SetupUI();
    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    // Setup the audio service
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
    audio_service_.Start();
    ESP_LOGI(TAG, "After board/audio init");
    SystemInfo::PrintHeapStats();

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
#ifdef REMINDER_RESPONSE_DIAG
        if (reminder_response_listening_) {
            if (speaking) {
                reminder_response_vad_speaking_.store(true, std::memory_order_relaxed);
            } else if (reminder_response_vad_speaking_.exchange(false, std::memory_order_relaxed)) {
                ESP_LOGI(TAG, "Reminder response: local VAD detected end of speech (silence)");
            }
        }
#endif
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    callbacks.on_playback_drained = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_PLAYBACK_DRAINED);
    };
    callbacks.on_playback_progress = [this](uint32_t playback_id, uint32_t media_position_ms) {
        notify_player_.OnPlaybackProgress(playback_id, media_position_ms);
    };
    audio_service_.SetCallbacks(callbacks);

    // Load local fonts, images and speech models before starting the network. A pending
    // update must finish first: these resources can reference the partition being rewritten.
    {
        Settings settings("assets", false);
        if (settings.GetString("download_url").empty()) {
            CheckAssetsVersion();
        }
    }

    // Add state change listeners
    state_machine_.AddStateChangeListener([this](DeviceState old_state, DeviceState new_state) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_STATE_CHANGED);
    });

    // Start the clock timer to update the status bar
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    // Add MCP common tools (only once during initialization)
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();
    // The reminder feature keeps its tools in its own translation unit; the manager is a member, so
    // both transports reach the same task list.
    RegisterReminderTools(reminder_manager_,
        [this](const std::string& song_id, std::string& error) {
            if (music_test_songs_.empty()) {
                error = "Music library is not loaded. Call self.music.list, wait until status=ready, then retry.";
                return false;
            }
            const auto it = std::find_if(music_test_songs_.begin(), music_test_songs_.end(),
                [&song_id](const MusicPlayer::Track& track) { return track.id == song_id; });
            if (it == music_test_songs_.end()) {
                error = "song_id is not in the current music library. Call self.music.list and use an exact returned id.";
                return false;
            }
            return true;
        });
    RegisterWaterTools(water_purifier_client_);
    RegisterMusicTools();

    // On-demand Wi-Fi log mirror controls. The service is off by default and is
    // started only when the user explicitly asks Xiaozhi to enable debugging.
    mcp_server.AddTool(
        "self.wifi_log.start",
        "按用户明确要求开启或续期开机设备的无线日志调试服务。用户说“打开无线日志”“我要调试设备”“继续保持调试服务”等意图时调用。服务监听 TCP 2323；连续 10 分钟没有日志传输/调试活动自动关闭，最长运行 30 分钟。重复调用只续期 10 分钟空闲计时，不延长 30 分钟最长运行期限。正常语音、MQTT、UDP 音频不依赖此服务。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            if (!WifiLogServer::Start()) {
                return std::unexpected("无线日志服务启动失败，检查 USB 串口日志中的 WifiLogServer 错误。");
            }
            cJSON* result = cJSON_CreateObject();
            if (result == nullptr) return std::unexpected("无法创建无线日志服务状态结果。");
            cJSON_AddStringToObject(result, "status", "running");
            cJSON_AddNumberToObject(result, "tcp_port", 2323);
            cJSON_AddNumberToObject(result, "idle_timeout_seconds", 600);
            cJSON_AddNumberToObject(result, "maximum_runtime_seconds", 1800);
            cJSON_AddNumberToObject(result, "tracked_open_sockets", WifiLogServer::GetSocketCount());
            cJSON_AddStringToObject(result, "note", "电脑可连接设备IP的TCP 2323端口查看日志。");
            return result;
        });

    mcp_server.AddTool(
        "self.wifi_log.stop",
        "按用户明确要求关闭无线日志调试服务。立即请求停止，不阻塞语音主任务；无线日志工作任务会在下一次轮询（通常不超过100毫秒）中关闭客户端和监听 socket。返回 stopping 时表示正在回收，后续可用 self.wifi_log.status 确认归零。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            WifiLogServer::Stop();
            cJSON* result = cJSON_CreateObject();
            if (result == nullptr) return std::unexpected("无法创建无线日志服务状态结果。");
            cJSON_AddStringToObject(result, "status",
                WifiLogServer::IsStopping() ? "stopping" :
                (WifiLogServer::IsRunning() ? "running" : "stopped"));
            cJSON_AddNumberToObject(result, "tracked_open_sockets", WifiLogServer::GetSocketCount());
            return result;
        });

    mcp_server.AddTool(
        "self.wifi_log.status",
        "查询无线日志调试服务是否运行，以及本服务自己创建且尚未关闭的 TCP socket 数量。用户询问无线日志是否开启或资源回收情况时调用。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            cJSON* result = cJSON_CreateObject();
            if (result == nullptr) return std::unexpected("无法创建无线日志服务状态结果。");
            cJSON_AddStringToObject(result, "status",
                WifiLogServer::IsStopping() ? "stopping" :
                (WifiLogServer::IsRunning() ? "running" : "stopped"));
            cJSON_AddNumberToObject(result, "tcp_port", 2323);
            cJSON_AddNumberToObject(result, "tracked_open_sockets", WifiLogServer::GetSocketCount());
            cJSON_AddNumberToObject(result, "idle_timeout_seconds", 600);
            cJSON_AddNumberToObject(result, "maximum_runtime_seconds", 1800);
            return result;
        });
    mcp_server.AddTool(
        "self.device_management.start",
        "按用户明确要求临时开启小智设备管理网页服务。用户说“打开设备管理页面”“我要导入TF卡歌曲索引”或“我要升级固件”等意图时调用。服务同时开启 TCP 8080 歌曲索引管理页和 TCP 8081 固件升级页；页面被访问或上传时续期，连续 10 分钟没有 HTTP 活动自动关闭。Wi-Fi 断开时立即停止；设备联网后不会自动开启。返回端口：8080 的 /music-index，8081 的 /。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            if (!DeviceManagementHttpService::Start()) {
                return std::unexpected("设备管理网页服务启动失败，请确认设备 Wi-Fi 已连接并检查串口日志。");
            }
            cJSON* result = cJSON_CreateObject();
            if (result == nullptr) return std::unexpected("无法创建设备管理服务状态结果。");
            cJSON_AddStringToObject(result, "status", "running");
            cJSON_AddNumberToObject(result, "music_index_port", 8080);
            cJSON_AddStringToObject(result, "music_index_path", "/music-index");
            cJSON_AddNumberToObject(result, "firmware_ota_port", 8081);
            cJSON_AddStringToObject(result, "firmware_ota_path", "/");
            cJSON_AddNumberToObject(result, "idle_timeout_seconds", 600);
            return result;
        });

    // Registration is complete here, so this is the only place the whole inventory exists.
    // It is logged because a server that accepts a bounded number of tools drops the rest
    // quietly: the only sign on this device was an alert at boot and a sad face, which is
    // easy to see and hard to connect to a tool list.
    mcp_server.LogToolInventory();

    // Set network event callback for UI updates and network state handling
    board.SetNetworkEventCallback([this](NetworkEvent event, const std::string& data) {
        auto display = Board::GetInstance().GetDisplay();

        switch (event) {
            case NetworkEvent::Scanning:
                display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::Connecting: {
                if (data.empty()) {
                    // Cellular network - registering without carrier info yet
                    display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                } else {
                    // WiFi or cellular with carrier info
                    std::string msg = Lang::Strings::CONNECT_TO;
                    msg += data;
                    msg += "...";
                    display->ShowNotification(msg.c_str(), 30000);
                }
                break;
            }
            case NetworkEvent::Connected: {
                std::string msg = Lang::Strings::CONNECTED_TO;
                msg += data;
                display->ShowNotification(msg.c_str(), 30000);
                // The TCP log mirror is intentionally started only by an explicit voice/MCP request.

                // Device-management HTTP services are started only on explicit voice request.
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_CONNECTED);
                break;
            }
            case NetworkEvent::Disconnected:
                xEventGroupSetBits(event_group_, MAIN_EVENT_NETWORK_DISCONNECTED);
                break;
            case NetworkEvent::WifiConfigModeEnter:
                // WiFi config mode enter is handled by WifiBoard internally
                break;
            case NetworkEvent::WifiConfigModeExit:
                // WiFi config mode exit is handled by WifiBoard internally
                break;
            // Cellular modem specific events
            case NetworkEvent::ModemDetecting:
                display->SetStatus(Lang::Strings::DETECTING_MODULE);
                break;
            case NetworkEvent::ModemErrorNoSim:
                Alert(Lang::Strings::ERROR, Lang::Strings::PIN_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_PIN);
                break;
            case NetworkEvent::ModemErrorRegDenied:
                Alert(Lang::Strings::ERROR, Lang::Strings::REG_ERROR, "warning",
                      Lang::Sounds::OGG_ERR_REG);
                break;
            case NetworkEvent::ModemErrorInitFailed:
                Alert(Lang::Strings::ERROR, Lang::Strings::MODEM_INIT_ERROR, "warning",
                      Lang::Sounds::OGG_EXCLAMATION);
                break;
            case NetworkEvent::ModemErrorTimeout:
                display->SetStatus(Lang::Strings::REGISTERING_NETWORK);
                break;
        }
    });

    // Start network asynchronously
    board.StartNetwork();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);
}

void Application::Run() {
    // Set the priority of the main task to 10
    vTaskPrioritySet(nullptr, 10);

    const EventBits_t ALL_EVENTS =
        MAIN_EVENT_SCHEDULE | MAIN_EVENT_SEND_AUDIO | MAIN_EVENT_WAKE_WORD_DETECTED |
        MAIN_EVENT_VAD_CHANGE | MAIN_EVENT_CLOCK_TICK | MAIN_EVENT_ERROR |
        MAIN_EVENT_NETWORK_CONNECTED | MAIN_EVENT_NETWORK_DISCONNECTED | MAIN_EVENT_TOGGLE_CHAT |
        MAIN_EVENT_START_LISTENING | MAIN_EVENT_STOP_LISTENING | MAIN_EVENT_ACTIVATION_DONE |
        MAIN_EVENT_STATE_CHANGED | MAIN_EVENT_PLAYBACK_DRAINED | MAIN_EVENT_STARTUP_HINT_TIMEOUT |
        MAIN_EVENT_PROTOCOL_PENDING | MAIN_EVENT_REMINDER_REPEAT;

    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, ALL_EVENTS, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
            }
            StopPcmTts("protocol error");
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_NETWORK_CONNECTED) {
            HandleNetworkConnectedEvent();
        }

        if (bits & MAIN_EVENT_NETWORK_DISCONNECTED) {
            HandleNetworkDisconnectedEvent();
        }

        if (bits & MAIN_EVENT_ACTIVATION_DONE) {
            HandleActivationDoneEvent();
        }

        if (bits & MAIN_EVENT_STATE_CHANGED) {
            HandleStateChangedEvent();
        }

        if (bits & MAIN_EVENT_REMINDER_REPEAT) {
            if (reminder_repeat_task_ && reminder_second_pass_) {
                ESP_LOGI(TAG, "Starting second reminder announcement for %lu",
                         static_cast<unsigned long>(reminder_repeat_task_->id));
                StartReminderTts(*reminder_repeat_task_);
            }
        }

        if (bits & MAIN_EVENT_PLAYBACK_DRAINED) {
            if (audio_service_.IsPlaybackIdle()) {
                notify_player_.OnPlaybackDrained();
                if (pending_reminder_after_chime_) {
                    ReminderTask task = std::move(*pending_reminder_after_chime_);
                    pending_reminder_after_chime_.reset();
                    StartReminderTts(task);
                }
            }
            // Deferred listening start (auto mode): the playback queue has
            // drained, so it is now safe to enable voice processing.
            if (pending_listening_start_ && GetDeviceState() == kDeviceStateListening &&
                audio_service_.IsPlaybackIdle()) {
                pending_listening_start_ = false;
                StartListeningAudio();
            }
        }

        if (bits & MAIN_EVENT_TOGGLE_CHAT) {
            HandleToggleChatEvent();
        }

        if (bits & MAIN_EVENT_START_LISTENING) {
            HandleStartListeningEvent();
        }

        if (bits & MAIN_EVENT_STOP_LISTENING) {
            HandleStopListeningEvent();
        }

        if ((bits & MAIN_EVENT_PROTOCOL_PENDING) && protocol_) {
            protocol_->ProcessPending();
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
#ifdef REMINDER_RESPONSE_DIAG
                if (reminder_response_listening_) reminder_audio_popped_++;
#endif
                if (protocol_) {
                    const bool sent = protocol_->SendAudio(std::move(packet));
#ifdef REMINDER_RESPONSE_DIAG
                    if (reminder_response_listening_) {
                        reminder_audio_attempted_++;
                        if (sent) reminder_audio_sent_++;
                        else reminder_audio_failed_++;
                    }
#endif
                    if (!sent) {
                        // Drop the remaining packets. Leaving them in the queue would
                        // stall the Opus codec task (it waits for queue space), which in
                        // turn deadlocks the whole audio input pipeline, as no new
                        // MAIN_EVENT_SEND_AUDIO event would ever be triggered again.
                        while (audio_service_.PopPacketFromSendQueue()) {
#ifdef REMINDER_RESPONSE_DIAG
                            if (reminder_response_listening_) reminder_audio_discarded_++;
#endif
                        }
                        break;
                    }
                } else {
#ifdef REMINDER_RESPONSE_DIAG
                    if (reminder_response_listening_) reminder_audio_discarded_++;
#endif
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            HandleWakeWordDetectedEvent();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (GetDeviceState() == kDeviceStateListening) {
                // Do not cancel a queued music handoff from VAD alone. The VAD flag can
                // remain asserted by residual audio after the assistant's TTS; treating it
                // as a new user turn leaves the device listening indefinitely. A real
                // barge-in is identified by the wake-word event below.
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            DeviceManagementHttpService::CheckIdle();
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();

            // Reminders: settle the tasks that are due and speak the next one when the device is
            // idle.
            HandleReminderTick();

            // Print debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                SystemInfo::PrintHeapStats();
#ifdef REMINDER_RESPONSE_DIAG
                if (reminder_response_listening_) {
                    ESP_LOGI(TAG,
                             "Reminder audio uplink 10s: popped=%lu attempted=%lu sent=%lu failed=%lu discarded=%lu",
                             static_cast<unsigned long>(reminder_audio_popped_),
                             static_cast<unsigned long>(reminder_audio_attempted_),
                             static_cast<unsigned long>(reminder_audio_sent_),
                             static_cast<unsigned long>(reminder_audio_failed_),
                             static_cast<unsigned long>(reminder_audio_discarded_));
                    reminder_audio_popped_ = reminder_audio_attempted_ = 0;
                    reminder_audio_sent_ = reminder_audio_failed_ = reminder_audio_discarded_ = 0;
                }
#endif
                // SystemInfo::PrintTaskList();
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
            }
        }
        if (bits & MAIN_EVENT_STARTUP_HINT_TIMEOUT) {
            HideStartupWakeWordHint();
        }
        ShowStartupWakeWordHint();
    }
}

void Application::HandleNetworkConnectedEvent() {
    ESP_LOGI(TAG, "Network connected");
    // Music is optional. Do not probe the music server during core network startup:
    // even an asynchronous request competes with the first cloud activation connection.
    // The library is fetched on demand by self.music.list or when a music alarm is due.
    auto state = GetDeviceState();

    if (state == kDeviceStateStarting || state == kDeviceStateWifiConfiguring) {
        // Network is ready, start activation
        SetDeviceState(kDeviceStateActivating);
        if (activation_task_handle_ != nullptr) {
            ESP_LOGW(TAG, "Activation task already running");
            return;
        }

        xTaskCreate(
            [](void* arg) {
                Application* app = static_cast<Application*>(arg);
                app->ActivationTask();
                app->activation_task_handle_ = nullptr;
                vTaskDelete(NULL);
            },
            "activation", 4096 * 2, this, 2, &activation_task_handle_);
    }

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleNetworkDisconnectedEvent() {
    // Close current conversation when network disconnected
    auto state = GetDeviceState();
    if (state == kDeviceStateNotifying) {
        StopNotification();
    }
    StopPcmTts("network disconnected");
    if (state == kDeviceStateConnecting || state == kDeviceStateListening ||
        state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Closing audio channel due to network disconnection");
        protocol_->CloseAudioChannel();
    }

    // Release optional network workers as soon as Wi-Fi disconnects.
    DeviceManagementHttpService::Stop();
    water_purifier_client_.Stop();

    // Update the status bar immediately to show the network state
    auto display = Board::GetInstance().GetDisplay();
    display->UpdateStatusBar(true);
}

void Application::HandleActivationDoneEvent() {
    ESP_LOGI(TAG, "Activation done");

    SystemInfo::PrintHeapStats();
    SetDeviceState(kDeviceStateIdle);

    // The purifier WebSocket starts only when a voice tool requests live status/control.

    // Warm the optional music library only after cloud activation has completed. This avoids
    // competing with the first activation connection while ensuring the first user music request
    // normally receives a ready snapshot instead of an immediate asynchronous "loading" result.
    if (!music_library_list_ready_for_mcp_ && !music_library_client_.IsFetching()) {
        const bool started = music_library_client_.FetchAsync(
            kMusicServerBaseUrl,
            [this](bool success, const std::vector<MusicPlayer::Track>& songs,
                   const std::string& fetch_error) {
                Schedule([this, success, songs, fetch_error]() {
                    if (success) {
                        music_test_songs_ = songs;
                        music_library_list_ready_for_mcp_ = true;
                        music_library_retry_not_before_ms_ = 0;
                        music_library_last_error_.clear();
                        ESP_LOGI(TAG, "Startup music library prefetch ready: %u song(s)",
                                 static_cast<unsigned>(music_test_songs_.size()));
                    } else {
                        music_library_last_error_ = fetch_error.empty()
                            ? "音乐服务器暂时不可用。" : fetch_error;
                        music_library_retry_not_before_ms_ =
                            NowMonotonicMs() + 30 * 1000;
                        ESP_LOGW(TAG, "Startup music library prefetch failed: %s",
                                 music_library_last_error_.c_str());
                    }
                });
            });
        if (started) {
            ESP_LOGI(TAG, "Started startup music library prefetch");
        }
    }

    has_server_time_ = ota_->HasServerTime();

    // Protocol start may have already raised MAIN_EVENT_ERROR. Do not replace
    // that alert with the "ready" UI/sound — the main loop can process both
    // events back-to-back because the activation task is lower priority.
    const bool has_error = !last_error_message_.empty();
    if (!startup_completed_) {
        startup_completed_ = true;
        pending_startup_wake_word_hint_ = !has_error;
    }
    if (!has_error) {
        auto display = Board::GetInstance().GetDisplay();
        std::string message = std::string(Lang::Strings::VERSION) + ota_->GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
    }

    // Release OTA object after activation is complete
    ota_.reset();
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);

    if (!has_error) {
        Schedule([this]() {
            // Play the success sound to indicate the device is ready
            audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
        });
    }
}

void Application::ActivationTask() {
    // Create OTA object for activation process
    ota_ = std::make_unique<Ota>();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version
    CheckNewVersion();

    // Initialize the protocol
    InitializeProtocol();

    // Signal completion to main loop
    xEventGroupSetBits(event_group_, MAIN_EVENT_ACTIVATION_DONE);
}

void Application::CheckAssetsVersion() {
    // Only allow CheckAssetsVersion to be called once
    if (assets_version_checked_) {
        return;
    }
    assets_version_checked_ = true;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }

    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_download", Lang::Sounds::OGG_UPGRADE);

        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success =
            assets.Download(download_url, [this, display](int progress, size_t speed) -> void {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                Schedule([display, message = std::string(buffer)]() {
                    display->SetChatMessage("system", message.c_str());
                });
            });

        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "cancel",
                  Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            SetDeviceState(kDeviceStateActivating);
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    // "robot_2" is declared only by a board shipping its own pack: esp-vocat maps it to
    // neutral.eaf, and the rgb-matrix display special-cases the string. None of the shared
    // esp_emote_assets packs (320_240, 360_360, 1024_600) declares it, so on every board that
    // uses one this call fails, logs two errors and leaves whatever face was already up.
    // Fall back to an emotion all three packs do declare.
    if (!display->SetEmotion("robot_2")) {
        display->SetEmotion("neutral");
    }
}

void Application::CheckNewVersion() {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10;  // Initial retry delay in seconds

    auto& board = Board::GetInstance();
    while (true) {
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        auto check = ota_->CheckVersion();
        if (!check) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            const auto& err = check.error();
            char error_message[160];
            int error_message_length =
                snprintf(error_message, sizeof(error_message), "%s", err.ToString().c_str());
            if (error_message_length < 0 ||
                error_message_length >= static_cast<int>(sizeof(error_message))) {
                snprintf(error_message, sizeof(error_message), "%s", err.Message());
            }

            char buffer[320];
            int alert_message_length =
                snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED,
                         retry_delay, error_message);
            if (alert_message_length < 0 ||
                alert_message_length >= static_cast<int>(sizeof(buffer))) {
                snprintf(buffer, sizeof(buffer), "%s", err.Message());
            }
            Alert(Lang::Strings::ERROR, buffer, "cloud_off", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay,
                     retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (GetDeviceState() == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2;  // Double the retry delay
            continue;
        }
        retry_count = 0;
        retry_delay = 10;  // Reset retry delay

        if (ota_->HasNewVersion()) {
            if (UpgradeFirmware(ota_->GetFirmwareUrl(), ota_->GetFirmwareVersion())) {
                return;  // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation
        }

        // No new version, mark the current version as valid
        ota_->MarkCurrentVersionValid();
        if (!ota_->HasActivationCode() && !ota_->HasActivationChallenge()) {
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota_->HasActivationCode()) {
            ShowActivationCode(ota_->GetActivationCode(), ota_->GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota_->Activate();
            if (err == ESP_OK) {
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (GetDeviceState() == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::InitializeProtocol() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();

    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    if (ota_->HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota_->HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() { DismissAlert(); });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });

    protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
        if (pcm_tts_player_.IsBusy()) {
            // §9.5: the shared playback path belongs to the local PCM session. Decoding an Opus
            // frame here would interleave two sources and skew EndPcmPlayback()'s drain check.
            pcm_tts_dropped_packets_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (GetDeviceState() == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });

    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG,
                     "Server sample rate %d does not match device output sample rate %d, "
                     "resampling may cause distortion",
                     protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });

    protocol_->OnServerGoodbye([this]() {
        if (reminder_response_listening_) {
            ReminderTask task;
            if (reminder_manager_.GetAwaitingResponseTask(task)) {
                if (reminder_manager_.PauseReminder(task.id)) {
                    ESP_LOGI(TAG, "Reminder %u paused after server goodbye",
                             static_cast<unsigned long>(task.id));
                }
            }
            reminder_response_listening_ = false;
            reminder_response_resolution_pending_ = false;
            reminder_response_deadline_ms_ = 0;
        }
    });

    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        Schedule([this]() {
            music_exit_after_tts_ = false;
            music_exit_tts_started_ = false;
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
            // The assistant confirmation owns the voice channel. Once it closes and the
            // device is idle, explicitly hand off any music request queued by an MCP tool.
            TryStartPendingRecommendation();
            TryStartPendingMusic();
        });
    });

    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (!cJSON_IsString(type)) {
            ESP_LOGW(TAG, "Incoming JSON message has no type");
            return;
        }
        if (strcmp(type->valuestring, "notify") == 0) {
            auto audio_url = cJSON_GetObjectItem(root, "audio_url");
            if (!cJSON_IsString(audio_url) || audio_url->valuestring[0] == '\0') {
                ESP_LOGW(TAG, "Notify message requires audio_url");
                return;
            }

            std::vector<NotifySubtitle> subtitles;
            auto subtitles_json = cJSON_GetObjectItem(root, "subtitles");
            if (subtitles_json != nullptr && !cJSON_IsArray(subtitles_json)) {
                ESP_LOGW(TAG, "Notify subtitles must be an array");
                return;
            }
            if (cJSON_IsArray(subtitles_json)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach (item, subtitles_json) {
                    auto start_ms = cJSON_GetObjectItem(item, "start_ms");
                    auto text = cJSON_GetObjectItem(item, "text");
                    if (!cJSON_IsNumber(start_ms) || start_ms->valuedouble < 0 ||
                        start_ms->valuedouble > std::numeric_limits<uint32_t>::max() ||
                        !cJSON_IsString(text)) {
                        ESP_LOGW(TAG, "Ignoring invalid notify subtitle");
                        continue;
                    }
                    subtitles.push_back({.start_ms = static_cast<uint32_t>(start_ms->valuedouble),
                                         .text = text->valuestring});
                }
            }

            Schedule([this, url = std::string(audio_url->valuestring),
                      subtitles = std::move(subtitles)]() mutable {
                StartNotification(std::move(url), std::move(subtitles));
            });
        } else if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (!cJSON_IsString(state)) {
                return;
            }
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    if (pcm_tts_player_.IsBusy()) {
                        // A local PCM utterance owns the speaking state and the playback path, so
                        // switching here would interleave server Opus with it (§9.5).
                        ESP_LOGW(TAG, "Ignoring TTS start while a PCM TTS session is active");
                        return;
                    }
                    if (reminder_response_listening_) reminder_response_deadline_ms_ = 0;
                    // Arm the music handoff only when the assistant actually starts its
                    // post-tool confirmation. Earlier TTS segments must not close the session.
                    if (music_exit_after_tts_) {
                        music_exit_tts_started_ = true;
                        ESP_LOGI(TAG, "Music request: waiting for assistant confirmation to finish");
                    }
                    aborted_ = false;
                    SetDeviceState(kDeviceStateSpeaking);
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    if (pcm_tts_player_.IsBusy()) {
                        ESP_LOGW(TAG, "Ignoring TTS stop while a PCM TTS session is active");
                        return;
                    }
                    if (GetDeviceState() == kDeviceStateSpeaking &&
                        music_exit_after_tts_ && music_exit_tts_started_) {
                        music_exit_after_tts_ = false;
                        music_exit_tts_started_ = false;
                        ESP_LOGI(TAG, "Music request: assistant confirmation finished; closing conversation");
                        if (protocol_ && protocol_->IsAudioChannelOpened()) {
                            protocol_->CloseAudioChannel();
                        } else {
                            SetDeviceState(kDeviceStateIdle);
                        }
                        return;
                    }
                    if (GetDeviceState() == kDeviceStateSpeaking) {
                        if (reminder_response_listening_) {
                            ReminderTask waiting;
                            if (reminder_manager_.GetAwaitingResponseTask(waiting)) {
                                reminder_response_resolution_pending_ = false;
                                SetDeviceState(kDeviceStateListening);
                            } else {
                                reminder_response_listening_ = false;
                                reminder_response_resolution_pending_ = false;
                                reminder_response_deadline_ms_ = 0;
                                SetDeviceState(kDeviceStateIdle);
                                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
                            }
                        } else if (listening_mode_ == kListeningModeManualStop) {
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    std::vector<TextGlyph> glyphs;
                    uint8_t bpp = 0;
                    if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                        glyphs.clear();
                    }
                    ESP_LOGI(TAG, "<< %s", text->valuestring);
                    Schedule([display, message = std::string(text->valuestring),
                              glyphs = std::move(glyphs), bpp]() {
                        display->AddTextGlyphs(glyphs, bpp);
                        display->SetChatMessage("assistant", message.c_str());
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                std::vector<TextGlyph> glyphs;
                uint8_t bpp = 0;
                if (!TextGlyphPayload::Parse(root, glyphs, bpp)) {
                    glyphs.clear();
                }
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([display, message = std::string(text->valuestring),
                          glyphs = std::move(glyphs), bpp]() {
                    display->AddTextGlyphs(glyphs, bpp);
                    display->SetChatMessage("user", message.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() { Reboot(); });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                Alert(status->valuestring, message->valuestring, emotion->valuestring,
                      Lang::Sounds::OGG_VIBRATION);
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            CJsonStringUniquePtr root_json(cJSON_PrintUnformatted(root));
            ESP_LOGI(TAG, "Received custom message: %s", root_json ? root_json.get() : "");
            if (cJSON_IsObject(payload)) {
                CJsonStringUniquePtr payload_json(cJSON_PrintUnformatted(payload));
                if (payload_json) {
                    Schedule([this, display, payload_str = std::string(payload_json.get())]() {
                        display->SetChatMessage("system", payload_str.c_str());
                    });
                }
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });

    protocol_->Start();
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{
        {digit_sound{'0', Lang::Sounds::OGG_0}, digit_sound{'1', Lang::Sounds::OGG_1},
         digit_sound{'2', Lang::Sounds::OGG_2}, digit_sound{'3', Lang::Sounds::OGG_3},
         digit_sound{'4', Lang::Sounds::OGG_4}, digit_sound{'5', Lang::Sounds::OGG_5},
         digit_sound{'6', Lang::Sounds::OGG_6}, digit_sound{'7', Lang::Sounds::OGG_7},
         digit_sound{'8', Lang::Sounds::OGG_8}, digit_sound{'9', Lang::Sounds::OGG_9}}};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
                               [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion,
                        const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    last_error_message_.clear();
    if (GetDeviceState() == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() { xEventGroupSetBits(event_group_, MAIN_EVENT_TOGGLE_CHAT); }

void Application::StartListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_START_LISTENING); }

void Application::StopListening() { xEventGroupSetBits(event_group_, MAIN_EVENT_STOP_LISTENING); }

void Application::HandleToggleChatEvent() {
    const std::string tf_pause_result = DFPlayerController::GetInstance().PauseIfPlaying();
    ESP_LOGI(TAG, "BOOT chat toggle: TF-player pause-if-playing: %s", tf_pause_result.c_str());

    if (music_player_.IsBusy()) {
        music_pause_reason_ = MusicHistoryManager::PauseReason::kConversation;
        music_resume_after_interruption_ = music_player_.Pause();
        if (!music_resume_after_interruption_) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
            pending_toggle_chat_after_music_ = false;
        } else {
            pending_toggle_chat_after_music_ = true;
        }
        ESP_LOGI(TAG, "Music pause requested; native chat toggle will continue after PCM drain");
        return;
    }
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }
    if (state == kDeviceStateSpeaking && StopPcmTts("chat toggle")) {
        // A local PCM utterance was cancelled; fall through as idle so the same click starts a
        // conversation instead of being swallowed by the cancel.
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        ListeningMode mode = GetDefaultListeningMode();
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
            return;
        }
        SetListeningMode(mode);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
    } else if (state == kDeviceStateListening) {
        protocol_->CloseAudioChannel();
    }
}

void Application::ContinueOpenAudioChannel(ListeningMode mode) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error)
            if (reminder_response_listening_) {
                ReminderTask waiting;
                if (reminder_manager_.GetAwaitingResponseTask(waiting)) {
                    reminder_manager_.DeferAwaitingResponse(waiting.id, kReminderRetryDelayMs);
                }
                reminder_response_listening_ = false;
                reminder_response_resolution_pending_ = false;
                reminder_response_deadline_ms_ = 0;
                board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            }
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    SetListeningMode(mode);
}

void Application::HandleStartListeningEvent() {
    if (music_player_.IsBusy()) {
        music_pause_reason_ = MusicHistoryManager::PauseReason::kConversation;
        music_resume_after_interruption_ = music_player_.Pause();
        if (!music_resume_after_interruption_) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
        }
        ESP_LOGI(TAG, "Music pause requested before push-to-talk; retry after it pauses");
        return;
    }
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
        state = kDeviceStateIdle;
    }
    if (state == kDeviceStateSpeaking && StopPcmTts("start listening")) {
        // Push-to-talk pressed during a local utterance: cancel it and listen instead.
        state = kDeviceStateIdle;
    }

    if (state == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (state == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (state == kDeviceStateIdle) {
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            // Schedule to let the state change be processed first (UI update)
            Schedule([this]() { ContinueOpenAudioChannel(kListeningModeManualStop); });
            return;
        }
        SetListeningMode(kListeningModeManualStop);
    } else if (state == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonNone);
        SetListeningMode(kListeningModeManualStop);
    }
}

void Application::HandleStopListeningEvent() {
    auto state = GetDeviceState();

    if (state == kDeviceStateNotifying) {
        StopNotification();
    } else if (state == kDeviceStateSpeaking) {
        // Releasing push-to-talk during a local utterance cancels it; a server TTS reply is left
        // alone, which matches the behaviour before PCM playback existed.
        StopPcmTts("stop listening");
    } else if (state == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    } else if (state == kDeviceStateListening) {
        if (protocol_) {
#ifdef REMINDER_RESPONSE_DIAG
            if (reminder_response_listening_) {
                ESP_LOGI(TAG, "Reminder response: SendStopListening() invoked");
            }
#endif
            protocol_->SendStopListening();
        }
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleWakeWordDetectedEvent() {
    // A barge-in means the user chose to continue talking instead of accepting the
    // music handoff. Keep the queued song, but do not close a later unrelated reply.
    if (music_exit_after_tts_) {
        music_exit_after_tts_ = false;
        music_exit_tts_started_ = false;
        ESP_LOGI(TAG, "Music handoff cancelled by wake-word interruption");
    }
    auto state = GetDeviceState();
    auto wake_word = audio_service_.GetLastWakeWord();

    if (!protocol_) {
        return;
    }

    if (music_player_.IsBusy()) {
        pending_music_wake_word_ = wake_word;
        music_resume_after_interruption_ = true;
        music_pause_reason_ = MusicHistoryManager::PauseReason::kConversation;
        if (!music_player_.Pause()) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
            pending_music_wake_word_.clear();
            music_resume_after_interruption_ = false;
        } else {
            ESP_LOGI(TAG, "Wake word detected during music; waiting for PCM drain before opening voice channel");
        }
        return;
    }

    if (state == kDeviceStateSpeaking && StopPcmTts("wake word detected")) {
        // A reminder or local reply was cancelled. Handle it before the protocol check so a local
        // utterance can still be interrupted while the device is offline.
        state = kDeviceStateIdle;
    }

    ESP_LOGI(TAG, "Wake word detected: %s (state: %d)", wake_word.c_str(), (int)state);

    if (state == kDeviceStateIdle) {
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateNotifying) {
        StopNotification();
        BeginWakeWordInvoke(wake_word);
    } else if (state == kDeviceStateSpeaking || state == kDeviceStateListening) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
        // Clear send queue to avoid sending residues to server
        while (audio_service_.PopPacketFromSendQueue())
            ;

        if (state == kDeviceStateListening) {
            protocol_->SendStartListening(GetDefaultListeningMode());
            audio_service_.ResetDecoder();
            audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
            // Re-enable wake word detection as it was stopped by the detection itself
            audio_service_.EnableWakeWordDetection(true);
        } else {
            // Play popup sound and start listening again
            play_popup_on_listening_ = true;
            SetListeningMode(GetDefaultListeningMode());
        }
    } else if (state == kDeviceStateActivating) {
        // Restart the activation check if the wake word is detected during activation
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::BeginWakeWordInvoke(const std::string& wake_word) {
    // Must run in the main task with the device in idle state
    audio_service_.EncodeWakeWord();

    // Always pass through the connecting state, even if the audio channel is
    // already opened. ContinueWakeWordInvoke() rejects any other state, so
    // skipping this transition would silently drop the wake word invocation.
    if (!SetDeviceState(kDeviceStateConnecting)) {
        // Wake word detection was stopped by the detection itself; restore it
        // so the device does not become unresponsive to wake words.
        audio_service_.EnableWakeWordDetection(true);
        return;
    }

    if (!protocol_->IsAudioChannelOpened()) {
        // Schedule to let the state change be processed first (UI update),
        // then continue with OpenAudioChannel which may block for ~1 second
        Schedule([this, wake_word]() { ContinueWakeWordInvoke(wake_word); });
        return;
    }
    // Channel already opened, continue directly
    ContinueWakeWordInvoke(wake_word);
}

void Application::ContinueWakeWordInvoke(const std::string& wake_word) {
    // Check state again in case it was changed during scheduling
    if (GetDeviceState() != kDeviceStateConnecting) {
        return;
    }

    // Switch to performance mode before connecting to reduce latency
    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);

    if (!protocol_->IsAudioChannelOpened()) {
        if (!protocol_->OpenAudioChannel()) {
            // Return to idle so the device is not stuck in the connecting
            // state (not every failure path reports a network error), and
            // wake word detection is re-enabled by the idle state handler.
            SetDeviceState(kDeviceStateIdle);
            return;
        }
    }

    ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
    // Encode and send the wake word data to the server
    while (auto packet = audio_service_.PopWakeWordPacket()) {
        protocol_->SendAudio(std::move(packet));
    }
    // Set the chat state to wake word detected
    protocol_->SendWakeWordDetected(wake_word);
    SetListeningMode(GetDefaultListeningMode());
#else
    // Set flag to play popup sound after state changes to listening
    // (PlaySound here would be cleared by ResetDecoder in EnableVoiceProcessing)
    play_popup_on_listening_ = true;
    SetListeningMode(GetDefaultListeningMode());
#endif
}

void Application::HandleStateChangedEvent() {
    DeviceState new_state = state_machine_.GetState();
    clock_ticks_ = 0;
    // Any state change invalidates a pending deferred listening start;
    // the Listening case below re-arms it when needed.
    pending_listening_start_ = false;

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto led = board.GetLed();
    led->OnStateChanged();

    switch (new_state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            // Resume test music only after the reminder response session has fully returned to Idle.
            if (new_state == kDeviceStateIdle && music_resume_after_interruption_ &&
                !pending_music_reminder_ && !pending_music_alarm_ &&
                !reminder_repeat_task_ && !reminder_response_listening_) {
                ReminderTask due_task;
                if (reminder_manager_.TakeNextDueTask(due_task)) {
                    pending_music_reminder_ = due_task;
                }
                if (!pending_music_reminder_) {
                    if (music_player_.GetState() == MusicPlayer::State::kPaused) {
                        MusicResumeTest();
                    } else {
                        music_resume_after_interruption_ = false;
                    }
                }
            }
            // New user-selected music is lower priority than reminders and only starts in Idle.
            if (new_state == kDeviceStateIdle) {
                TryStartPendingMusicAlarm();
                TryStartPendingRecommendation();
                TryStartPendingMusic();
            }
            // Keep a just-raised network error visible. SetDeviceState(idle)
            // queues STATE_CHANGED after Alert(), and the idle handler would
            // otherwise wipe the status, emotion, and chat message.
            if (last_error_message_.empty()) {
                display->SetStatus(Lang::Strings::STANDBY);
                display->ClearChatMessages();  // Clear messages first
                display->SetEmotion(
                    "neutral");  // Then set emotion (wechat mode checks child count)
            }
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(true);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Use the gap after an assistant turn, before microphone uplink starts, to deliver
            // one due reminder. Switch to Idle first because the existing reminder PCM path
            // requires Idle; its Speaking transition then owns microphone shutdown and playback.
            // Do not interrupt the dedicated response session for a reminder already being handled.
            if (!reminder_response_listening_ && !pending_reminder_after_chime_ &&
                !notify_player_.IsBusy() && !pcm_tts_player_.IsBusy() &&
                NowMonotonicMs() >= reminder_retry_not_before_ms_) {
                ReminderTask due_task;
                if (reminder_manager_.TakeNextDueTask(due_task)) {
                    ESP_LOGI(TAG, "Delivering reminder %lu in the post-response listening gap",
                             static_cast<unsigned long>(due_task.id));
                    SetDeviceState(kDeviceStateIdle);
                    StartReminderPlayback(due_task);
                    break;
                }
            }

            // Make sure the audio processor is running
            if (play_popup_on_listening_ || reminder_response_listening_ ||
                !audio_service_.IsAudioProcessorRunning()) {
                // For auto mode, wait for the playback queue to drain before enabling
                // voice processing. This prevents audio truncation when STOP arrives
                // late due to network jitter. Instead of blocking the main loop here,
                // defer the start until MAIN_EVENT_PLAYBACK_DRAINED arrives.
                if (listening_mode_ == kListeningModeAutoStop && !audio_service_.IsPlaybackIdle()) {
                    pending_listening_start_ = true;
                } else {
                    StartListeningAudio();
                }
            } else {
                ConfigureWakeWordForListening();
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            }
            // A local PCM utterance owns the shared playback path: ResetDecoder() would bump the
            // playback generation and truncate the stream (§9.5), so only clear Opus state here.
            if (!pcm_tts_player_.IsBusy()) {
                audio_service_.ResetDecoder();
            }
            break;
        case kDeviceStateNotifying:
            display->SetStatus(Lang::Strings::SPEAKING);
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
            break;
        case kDeviceStateWifiConfiguring:
            audio_service_.EnableVoiceProcessing(false);
            audio_service_.EnableWakeWordDetection(false);
            break;
        default:
            // Do nothing
            break;
    }
}

void Application::ShowStartupWakeWordHint() {
    // A coalesced activation/state event can queue another idle UI cleanup.
    // Wait for it before adding the hint, or ClearChatMessages() would erase it.
    if (!pending_startup_wake_word_hint_ ||
        (xEventGroupGetBits(event_group_) & MAIN_EVENT_STATE_CHANGED)) {
        return;
    }
    pending_startup_wake_word_hint_ = false;
    const auto state = GetDeviceState();
    const bool wake_word_running = audio_service_.IsWakeWordRunning();
    if (state != kDeviceStateIdle || !last_error_message_.empty() || !wake_word_running) {
        ESP_LOGI(TAG, "Startup wake word hint skipped (state=%d, wake word running=%d, error=%d)",
                 static_cast<int>(state), wake_word_running, !last_error_message_.empty());
        return;
    }

    const auto wake_words = audio_service_.GetWakeWords();
    std::string words;
    for (auto it = wake_words.begin(); it != wake_words.end(); ++it) {
        if (it->empty() || std::find(wake_words.begin(), it, *it) != it) {
            continue;
        }
        if (!words.empty()) {
            words += " / ";
        }
        words += *it;
    }
    if (words.empty()) {
        ESP_LOGW(TAG, "Startup wake word hint skipped: no available wake words");
        return;
    }
    std::string message = Lang::Strings::WAKE_WORD_HINT;
    const auto placeholder = message.find("%s");
    if (placeholder == std::string::npos) {
        ESP_LOGE(TAG, "Startup wake word hint skipped: invalid message template");
        return;
    }
    message.replace(placeholder, 2, words);
    if (startup_wake_word_hint_timer_ == nullptr) {
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto app = static_cast<Application*>(arg);
                    xEventGroupSetBits(app->event_group_, MAIN_EVENT_STARTUP_HINT_TIMEOUT);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "startup_hint",
            .skip_unhandled_events = false,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &startup_wake_word_hint_timer_));
    }
    ESP_LOGI(TAG, "Startup wake word hint: %s", message.c_str());
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", message.c_str());
    startup_wake_word_hint_message_ = std::move(message);
    ESP_ERROR_CHECK(esp_timer_start_once(startup_wake_word_hint_timer_, 5000 * 1000));
}

void Application::HideStartupWakeWordHint() {
    if (startup_wake_word_hint_message_.empty()) {
        return;
    }
    // A conversation or alert may have replaced the hint while its timer was running.
    Board::GetInstance().GetDisplay()->RemoveChatMessage("assistant",
                                                         startup_wake_word_hint_message_.c_str());
    startup_wake_word_hint_message_.clear();
}

void Application::StartListeningAudio() {
    // Runs in the main loop, either directly from HandleStateChangedEvent or
    // deferred via MAIN_EVENT_PLAYBACK_DRAINED once the playback queue drains.
    if (GetDeviceState() != kDeviceStateListening) {
        return;
    }

    // Send the start listening command
    protocol_->SendStartListening(listening_mode_);
    audio_service_.EnableVoiceProcessing(true);

    if (reminder_response_listening_) {
        ReminderTask waiting;
        if (reminder_manager_.GetAwaitingResponseTask(waiting)) {
            // No speech deadline: keep listening until the user speaks or resolves the reminder.
            // Each assistant TTS completion returns here and starts another unlimited turn.
            reminder_response_deadline_ms_ = 0;
            ESP_LOGI(TAG, "Listening for response to reminder %lu",
                     static_cast<unsigned long>(waiting.id));
        } else {
            reminder_response_listening_ = false;
            reminder_response_resolution_pending_ = false;
            reminder_response_deadline_ms_ = 0;
        }
    }

    ConfigureWakeWordForListening();

    // Play popup sound after ResetDecoder (in EnableVoiceProcessing) has been called
    if (play_popup_on_listening_) {
        play_popup_on_listening_ = false;
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    }
}

void Application::ConfigureWakeWordForListening() {
#ifdef CONFIG_WAKE_WORD_DETECTION_IN_LISTENING
    // Enable wake word detection in listening mode (configured via Kconfig)
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
#else
    // Disable wake word detection in listening mode
    audio_service_.EnableWakeWordDetection(false);
#endif
}

void Application::StartNotifyPlayerTest() {
    Schedule([this]() {
        if (GetDeviceState() != kDeviceStateIdle) {
            ESP_LOGW(TAG, "Notify player test ignored: device is not idle");
            return;
        }
        StartNotification(
            "https://raw.githubusercontent.com/laohei72/xiaozhi-esp32/4de00aed740595a8713b01f8332b9b2cf30685bc/main/assets/locales/zh-CN/welcome.ogg",
            std::vector<NotifySubtitle>());
    });
}

void Application::StartNotification(std::string audio_url, std::vector<NotifySubtitle> subtitles) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        music_player_.IsBusy()) {
        ESP_LOGW(TAG, "Ignoring notify message while device is busy");
        return;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.EnableVoiceProcessing(false);
    audio_service_.EnableWakeWordDetection(audio_service_.IsAfeWakeWord());
    audio_service_.ReleaseWakeWordResources();
    while (audio_service_.PopPacketFromSendQueue()) {
        // Discard microphone audio left over from a previous conversation.
    }

    if (!SetDeviceState(kDeviceStateNotifying)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    audio_service_.ResetDecoder();
    uint32_t playback_id = ++notification_playback_id_;
    if (playback_id == 0) {
        playback_id = ++notification_playback_id_;
    }
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);

    bool started = notify_player_.Start(
        std::move(audio_url), std::move(subtitles), playback_id,
        [this](uint32_t id, const std::string& text) {
            Schedule([this, id, text]() {
                if (GetDeviceState() == kDeviceStateNotifying && notification_playback_id_ == id) {
                    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
                }
            });
        },
        [this](uint32_t id, bool success) {
            Schedule([this, id, success]() { HandleNotificationFinished(id, success); });
        });

    if (!started) {
        ESP_LOGE(TAG, "Failed to start notification playback");
        StopNotification();
    }
}

void Application::StopNotification() {
    notify_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateNotifying) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::HandleNotificationFinished(uint32_t playback_id, bool success) {
    if (GetDeviceState() != kDeviceStateNotifying || notification_playback_id_ != playback_id) {
        return;
    }
    ESP_LOGI(TAG, "Notification playback %lu %s", static_cast<unsigned long>(playback_id),
             success ? "completed" : "failed");
    StopNotification();
}


void Application::MusicFetchTest() {
    Schedule([this]() {
        if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
            pcm_tts_player_.IsBusy() || music_player_.IsBusy() ||
            pending_music_reminder_.has_value() || pending_music_alarm_.has_value() ||
            reminder_response_listening_ || reminder_repeat_task_.has_value()) {
            std::printf("设备忙碌，暂不能读取曲库。请先结束对话或播放。\r\n");
            return;
        }
        const bool started = music_library_client_.FetchAsync(
            kMusicServerBaseUrl,
            [this](bool success, const std::vector<MusicPlayer::Track>& songs,
                   const std::string& error) {
                Schedule([this, success, songs, error]() {
                    if (!success) {
                        std::printf("读取曲库失败：%s\r\n", error.c_str());
                        return;
                    }
                    music_test_songs_ = songs;
                    music_library_list_ready_for_mcp_ = true;
                    music_library_retry_not_before_ms_ = 0;
                    music_library_last_error_.clear();
                    std::printf("曲库读取成功，共 %u 首歌曲：\r\n",
                                static_cast<unsigned>(music_test_songs_.size()));
                    for (size_t i = 0; i < music_test_songs_.size(); ++i) {
                        const auto& song = music_test_songs_[i];
                        const unsigned minutes = song.duration_ms / 60000;
                        const unsigned seconds = (song.duration_ms / 1000) % 60;
                        std::printf("  %u. %s (%u:%02u)\r\n",
                                    static_cast<unsigned>(i + 1), song.title.c_str(),
                                    minutes, seconds);
                    }
                });
            });
        if (!started) {
            std::printf("曲库读取任务未能启动（可能已有读取任务正在运行）。\r\n");
        } else {
            std::printf("正在从 %s 读取曲库……\r\n", kMusicServerBaseUrl);
        }
    });
}

void Application::AdvanceMusicPlanAfterCurrentTrack(bool skipped) {
    if (!music_plan_active_ || music_plan_tracks_.empty()) return;
    if (skipped) {
        ++music_plan_skipped_tracks_;
        ESP_LOGW(TAG, "Skipping failed music track %s; skipped_total=%u",
                 music_plan_tracks_[music_plan_index_].id.c_str(),
                 static_cast<unsigned>(music_plan_skipped_tracks_));
    }
    music_plan_current_track_retries_ = 0;
    ++music_plan_index_;
    if (music_plan_index_ >= music_plan_tracks_.size()) {
        music_plan_index_ = 0;
        ++music_plan_completed_rounds_;
        if (!music_plan_loop_ && music_plan_completed_rounds_ >= music_plan_repeat_count_) {
            ESP_LOGI(TAG, "Music playback plan completed: skipped_tracks=%u",
                     static_cast<unsigned>(music_plan_skipped_tracks_));
            music_plan_active_ = false;
            music_plan_tracks_.clear();
            music_plan_index_ = 0;
            music_plan_completed_rounds_ = 0;
            music_plan_repeat_count_ = 1;
            music_plan_loop_ = false;
            pending_music_play_.reset();
            return;
        }
    }
    pending_music_play_ = music_plan_tracks_[music_plan_index_];
}

void Application::HandleMusicSessionFinished(uint32_t session_id, MusicPlayer::Result result,
                                              const MusicPlayer::Track& finished_track,
                                              int64_t finished_unix, uint64_t finished_monotonic_ms) {
    if (result == MusicPlayer::Result::kStopped && music_history_replaced_) {
        music_history_manager_.FinalizeActive("replaced", finished_unix, finished_monotonic_ms);
        music_history_replaced_ = false;
    } else {
        music_history_manager_.OnPlaybackFinished(finished_track, result,
                                                  finished_unix, finished_monotonic_ms,
                                                  music_pause_reason_);
    }
    music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
    ESP_LOGI(TAG, "Music session %lu finished: %s", static_cast<unsigned long>(session_id),
             MusicPlayer::GetResultName(result));

    if (recommendation_active_ && recommendation_index_ < recommendation_tracks_.size() &&
        !recommendation_tracks_[recommendation_index_].local &&
        recommendation_tracks_[recommendation_index_].network_track.id == finished_track.id) {
        if (result == MusicPlayer::Result::kCompleted ||
            result == MusicPlayer::Result::kHttpError ||
            result == MusicPlayer::Result::kInvalidResponse ||
            result == MusicPlayer::Result::kAudioError ||
            result == MusicPlayer::Result::kTaskCreateFailed) {
            recommendation_active_ = false;
            recommendation_pending_ = true;
            ++recommendation_index_;
        } else if (result == MusicPlayer::Result::kStopped) {
            recommendation_active_ = false;
            recommendation_local_started_ = false;
            recommendation_pending_ = false;
            recommendation_awaiting_confirmation_ = false;
            recommendation_tracks_.clear();
            recommendation_index_ = 0;
        }
    }

    const bool belongs_to_active_plan =
        music_plan_active_ && music_plan_index_ < music_plan_tracks_.size() &&
        music_plan_tracks_[music_plan_index_].id == finished_track.id;
    if (belongs_to_active_plan && result == MusicPlayer::Result::kCompleted) {
        AdvanceMusicPlanAfterCurrentTrack(false);
    } else if (belongs_to_active_plan &&
               (result == MusicPlayer::Result::kHttpError ||
                result == MusicPlayer::Result::kInvalidResponse ||
                result == MusicPlayer::Result::kAudioError ||
                result == MusicPlayer::Result::kTaskCreateFailed)) {
        if (music_plan_current_track_retries_ < 2) {
            ++music_plan_current_track_retries_;
            pending_music_play_ = finished_track;
            ESP_LOGW(TAG, "Music track %s failed; retry %d/2, keeping the playlist active",
                     finished_track.id.c_str(), music_plan_current_track_retries_);
        } else {
            ESP_LOGE(TAG, "Music track %s failed after two retries; skipping to the next track",
                     finished_track.id.c_str());
            AdvanceMusicPlanAfterCurrentTrack(true);
        }
    }

    if (GetDeviceState() == kDeviceStateIdle && !music_player_.IsBusy()) {
        if (pending_toggle_chat_after_music_) {
            pending_toggle_chat_after_music_ = false;
            HandleToggleChatEvent();
            return;
        }
        if (!pending_music_wake_word_.empty() && !pending_music_reminder_ &&
            !pending_music_alarm_) {
            std::string wake_word = std::move(pending_music_wake_word_);
            pending_music_wake_word_.clear();
            BeginWakeWordInvoke(wake_word);
        } else if (!pending_music_reminder_) {
            audio_service_.EnableWakeWordDetection(true);
            TryStartPendingMusicAlarm();
            TryStartPendingRecommendation();
            TryStartPendingMusic();
        }
    }
}

void Application::TryStartPendingMusicAlarm() {
    if (!pending_music_alarm_ || GetDeviceState() != kDeviceStateIdle ||
        notify_player_.IsBusy() || pcm_tts_player_.IsBusy() ||
        pending_reminder_after_chime_.has_value() || reminder_repeat_task_.has_value() ||
        reminder_response_listening_) {
        return;
    }
    ReminderTask task = std::move(*pending_music_alarm_);
    pending_music_alarm_.reset();
    compound_music_deadline_ms_ = 0;
    StartMusicAlarm(task);
}

void Application::TryStartPendingMusic() {
    if (recommendation_pending_ || recommendation_active_ || recommendation_awaiting_confirmation_ || !pending_music_play_) return;
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        pcm_tts_player_.IsBusy() || music_player_.IsBusy() ||
        pending_music_reminder_.has_value() || pending_music_alarm_.has_value() ||
        pending_reminder_after_chime_.has_value() ||
        reminder_response_listening_ || reminder_repeat_task_.has_value()) return;
    ReminderTask due_task;
    if (reminder_manager_.TakeNextDueTask(due_task)) {
        pending_music_reminder_ = due_task;
        ESP_LOGI(TAG, "Deferring pending music for due reminder %lu", static_cast<unsigned long>(due_task.id));
        return;
    }
    const MusicPlayer::Track track = *pending_music_play_;
    audio_service_.EnableVoiceProcessing(false);
    const bool started = music_player_.Play(kMusicServerBaseUrl, track,
        [this, track](uint32_t id, MusicPlayer::Result playback_result) {
            const int64_t finished_unix = NowUnixSeconds();
            const uint64_t finished_monotonic = NowMonotonicMs();
            auto stats_result = MusicPreferenceStatsManager::NetworkResult::kFailed;
            if (playback_result == MusicPlayer::Result::kPaused) stats_result = MusicPreferenceStatsManager::NetworkResult::kPaused;
            else if (playback_result == MusicPlayer::Result::kCompleted) stats_result = MusicPreferenceStatsManager::NetworkResult::kCompleted;
            else if (playback_result == MusicPlayer::Result::kStopped) stats_result = MusicPreferenceStatsManager::NetworkResult::kStopped;
            music_preference_stats_manager_.OnNetworkFinished(id, stats_result,
                                                               finished_unix, finished_monotonic);
            Schedule([this, id, playback_result, track, finished_unix, finished_monotonic]() {
                HandleMusicSessionFinished(id, playback_result, track, finished_unix,
                                           finished_monotonic);
            });
        },
        [this](uint32_t id, const MusicPlayer::Track& started_track) {
            const MusicPlayer::Track track_copy = started_track;
            const int64_t started_unix = NowUnixSeconds();
            const uint64_t started_monotonic = NowMonotonicMs();
            music_preference_stats_manager_.OnNetworkStarted(
                id, track_copy.title, track_copy.duration_ms, false,
                started_unix, started_monotonic);
            Schedule([this, id, track_copy, started_unix, started_monotonic]() {
                music_history_manager_.OnPlaybackStarted(track_copy, started_unix, started_monotonic);
                ESP_LOGI(TAG, "Music history started for session %lu: %s",
                         static_cast<unsigned long>(id), track_copy.title.c_str());
            });
        });
    if (!started) {
        if (music_player_.GetState() == MusicPlayer::State::kError) {
            music_history_manager_.OnPlaybackFinished(track, MusicPlayer::Result::kTaskCreateFailed,
                                                      NowUnixSeconds(), NowMonotonicMs());
        }
        if (music_plan_active_ && music_plan_index_ < music_plan_tracks_.size() &&
            music_plan_tracks_[music_plan_index_].id == track.id) {
            if (music_plan_current_track_retries_ < 2) {
                ++music_plan_current_track_retries_;
                pending_music_play_ = track;
                ESP_LOGW(TAG, "Could not start music track %s; retry %d/2 without cancelling the plan",
                         track.id.c_str(), music_plan_current_track_retries_);
                audio_service_.EnableWakeWordDetection(true);
                Schedule([this]() { TryStartPendingMusic(); });
                return;
            }
            ESP_LOGE(TAG, "Could not start music track %s after two retries; skipping it",
                     track.id.c_str());
            AdvanceMusicPlanAfterCurrentTrack(true);
            audio_service_.EnableWakeWordDetection(true);
            Schedule([this]() { TryStartPendingMusic(); });
            return;
        }
        ESP_LOGE(TAG, "Could not start standalone music track %s", track.id.c_str());
        pending_music_play_.reset();
        audio_service_.EnableWakeWordDetection(true);
        return;
    }
    pending_music_play_.reset();
    ESP_LOGI(TAG, "Started planned music track: %s (track %u/%u, round %d)",
             track.title.c_str(), static_cast<unsigned>(music_plan_index_ + 1),
             static_cast<unsigned>(music_plan_tracks_.size()), music_plan_completed_rounds_ + 1);
}

void Application::MusicPlayTest(size_t one_based_index) {
    Schedule([this, one_based_index]() {
        if (one_based_index == 0 || one_based_index > music_test_songs_.size()) {
            std::printf("歌曲序号无效。请先执行 music list，再选择 1 到 %u。\r\n",
                        static_cast<unsigned>(music_test_songs_.size()));
            return;
        }
        // Keep only the newest explicit selection while the device is busy.
        pending_music_play_ = music_test_songs_[one_based_index - 1];
        music_resume_after_interruption_ = false;
        TryStartPendingMusic();
        if (pending_music_play_) {
            std::printf("已加入待播放请求：%s；设备回到空闲状态后播放。\r\n",
                        pending_music_play_->title.c_str());
        }
    });
}

void Application::MusicPauseTest() {
    Schedule([this]() {
        // An explicit user pause overrides any pending automatic-resume request.
        music_resume_after_interruption_ = false;
        music_pause_reason_ = MusicHistoryManager::PauseReason::kUser;
        if (!music_player_.Pause()) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
            std::printf("当前没有可暂停的音乐。\r\n");
            return;
        }
        std::printf("已请求暂停；等待已提交音频播放完毕后保存续播位置。\r\n");
        // The session callback restores wake-word detection only after the output queue drains.
    });
}

void Application::MusicResumeTest() {
    Schedule([this]() {
        if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
            pcm_tts_player_.IsBusy() || music_player_.IsBusy()) {
            std::printf("设备忙碌，不能恢复音乐。\r\n");
            return;
        }
        music_resume_after_interruption_ = false;
        // Keep wake-word detection enabled while resuming music.
        const bool started = music_player_.Resume(
            [this, resume_track = music_player_.GetCurrentTrack()](uint32_t session_id, MusicPlayer::Result result) {
                const int64_t finished_unix = NowUnixSeconds();
                const uint64_t finished_monotonic = NowMonotonicMs();
                auto stats_result = MusicPreferenceStatsManager::NetworkResult::kFailed;
                if (result == MusicPlayer::Result::kPaused) stats_result = MusicPreferenceStatsManager::NetworkResult::kPaused;
                else if (result == MusicPlayer::Result::kCompleted) stats_result = MusicPreferenceStatsManager::NetworkResult::kCompleted;
                else if (result == MusicPlayer::Result::kStopped) stats_result = MusicPreferenceStatsManager::NetworkResult::kStopped;
                music_preference_stats_manager_.OnNetworkFinished(
                    session_id, stats_result, finished_unix, finished_monotonic);
                Schedule([this, session_id, result, resume_track, finished_unix, finished_monotonic]() {
                    HandleMusicSessionFinished(session_id, result, resume_track,
                                               finished_unix, finished_monotonic);
                });
            },
            [this](uint32_t id, const MusicPlayer::Track& started_track) {
                const MusicPlayer::Track track_copy = started_track;
                const int64_t started_unix = NowUnixSeconds();
                const uint64_t started_monotonic = NowMonotonicMs();
                music_preference_stats_manager_.OnNetworkStarted(
                    id, track_copy.title, track_copy.duration_ms, true,
                    started_unix, started_monotonic);
                Schedule([this, id, track_copy, started_unix, started_monotonic]() {
                    music_history_manager_.OnPlaybackStarted(track_copy, started_unix, started_monotonic);
                    ESP_LOGI(TAG, "Music history resumed for session %lu: %s",
                             static_cast<unsigned long>(id), track_copy.title.c_str());
                });
            });
        if (!started) {
            audio_service_.EnableWakeWordDetection(true);
            std::printf("当前没有可恢复的暂停曲目。\r\n");
        } else {
            std::printf("正在从已确认的播放位置继续。\r\n");
        }
    });
}

void Application::MusicStopTest() {
    Schedule([this]() {
        // A manual stop must never be undone by an automatic interruption recovery.
        music_resume_after_interruption_ = false;
        music_plan_active_ = false;
        music_plan_tracks_.clear();
        pending_music_play_.reset();
        music_history_replaced_ = false;
        const bool music_was_busy = music_player_.IsBusy();
        if (!music_player_.Stop()) {
            std::printf("当前没有正在播放的音乐。\r\n");
            return;
        }
        if (!music_was_busy) {
            music_preference_stats_manager_.OnNetworkFinished(
                0, MusicPreferenceStatsManager::NetworkResult::kStopped,
                NowUnixSeconds(), NowMonotonicMs());
            music_history_manager_.FinalizeActive("stopped", NowUnixSeconds(), NowMonotonicMs());
        }
        if (!music_player_.IsBusy() && GetDeviceState() == kDeviceStateIdle) {
            audio_service_.EnableWakeWordDetection(true);
        }
        std::printf("已请求停止音乐。\r\n");
    });
}

void Application::MusicStatusTest() {
    Schedule([this]() {
        const auto state = music_player_.GetState();
        const auto track = music_player_.GetCurrentTrack();
        const uint64_t offset = music_player_.GetResumeOffsetBytes();
        std::printf("音乐状态：%s\r\n", MusicPlayer::GetStateName(state));
        if (!track.id.empty()) {
            std::printf("曲目：%s\r\n", track.title.c_str());
            std::printf("已确认续播位置：%llu / %llu bytes\r\n",
                        static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(track.size_bytes));
        }
    });
}


bool Application::MusicMcpRefresh(std::string& result, std::string& error) {
    auto make_status_result = [&result, &error](const char* status,
                                                 const char* message) -> bool {
        CJsonUniquePtr root(cJSON_CreateObject());
        if (!root) {
            error = "无法创建曲库刷新响应。";
            return false;
        }
        cJSON_AddStringToObject(root.get(), "status", status);
        cJSON_AddStringToObject(root.get(), "message", message);
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
        if (!encoded) {
            error = "无法编码曲库刷新响应。";
            return false;
        }
        result = encoded.get();
        return true;
    };

    if (music_library_client_.IsFetching()) {
        return make_status_result(
            "loading", "已有曲库读取或刷新请求正在进行，请稍后再查询曲库。");
    }

    const bool started = music_library_client_.FetchAsync(
        kMusicServerBaseUrl,
        [this](bool success, const std::vector<MusicPlayer::Track>& songs,
               const std::string& fetch_error) {
            Schedule([this, success, songs, fetch_error]() {
                if (success) {
                    music_test_songs_ = songs;
                    music_library_list_ready_for_mcp_ = true;
                    music_library_retry_not_before_ms_ = 0;
                    music_library_last_error_.clear();
                    ESP_LOGI(TAG, "Explicit MCP music library refresh ready: %u song(s)",
                             static_cast<unsigned>(music_test_songs_.size()));

                    if (pending_music_alarm_) {
                        const uint32_t reminder_id = pending_music_alarm_->id;
                        if (music_test_songs_.empty()) {
                            pending_music_alarm_.reset();
                            reminder_manager_.MarkPlaybackFailed(reminder_id);
                            reminder_retry_not_before_ms_ =
                                NowMonotonicMs() + kReminderRetryDelayMs;
                            ESP_LOGW(TAG, "Music library is empty; music alarm %lu remains retryable",
                                     static_cast<unsigned long>(reminder_id));
                        } else {
                            ReminderTask alarm = std::move(*pending_music_alarm_);
                            pending_music_alarm_.reset();
                            StartMusicAlarm(alarm);
                        }
                    }
                } else {
                    music_library_last_error_ = fetch_error.empty()
                        ? "音乐服务器暂时不可用。" : fetch_error;
                    music_library_retry_not_before_ms_ =
                        NowMonotonicMs() + 30 * 1000;
                    ESP_LOGW(TAG, "Explicit MCP music library refresh failed: %s",
                             music_library_last_error_.c_str());

                    if (pending_music_alarm_) {
                        const uint32_t reminder_id = pending_music_alarm_->id;
                        pending_music_alarm_.reset();
                        reminder_manager_.MarkPlaybackFailed(reminder_id);
                        reminder_retry_not_before_ms_ =
                            NowMonotonicMs() + kReminderRetryDelayMs;
                    }
                }
            });
        });

    if (!started && !music_library_client_.IsFetching()) {
        error = "无法启动曲库刷新任务，请稍后重试。";
        return false;
    }

    return make_status_result(
        "refreshing",
        "已开始从音乐服务器刷新曲库。刷新成功后会更新本地快照；失败时保留原有曲库。稍后调用 self.music.list 查看当前曲库。");
}

bool Application::MusicMcpList(const std::string& query, int offset, int limit, std::string& result, std::string& error) {
    if (music_library_client_.IsFetching()) {
        CJsonUniquePtr root(cJSON_CreateObject());
        if (!root) {
            error = "无法创建曲库响应。";
            return false;
        }
        cJSON_AddStringToObject(root.get(), "status", "loading");
        cJSON_AddStringToObject(root.get(), "message",
                                "曲库读取请求正在进行。请勿重复调用；本次请求完成后，等待用户再次提出播放请求。");
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
        if (!encoded) {
            error = "无法编码曲库响应。";
            return false;
        }
        result = encoded.get();
        return true;
    }

    if (!music_library_list_ready_for_mcp_ &&
        music_library_retry_not_before_ms_ != 0 &&
        NowMonotonicMs() < music_library_retry_not_before_ms_) {
        CJsonUniquePtr root(cJSON_CreateObject());
        if (!root) {
            error = "无法创建曲库响应。";
            return false;
        }
        cJSON_AddStringToObject(root.get(), "status", "unavailable");
        const std::string message = music_library_last_error_.empty()
            ? "音乐服务器暂时不可用，请稍后再试。" : music_library_last_error_;
        cJSON_AddStringToObject(root.get(), "message", message.c_str());
        cJSON_AddNumberToObject(
            root.get(), "retry_after_seconds",
            static_cast<double>((music_library_retry_not_before_ms_ - NowMonotonicMs() + 999) / 1000));
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
        if (!encoded) {
            error = "无法编码曲库响应。";
            return false;
        }
        result = encoded.get();
        return true;
    }

    if (!music_library_list_ready_for_mcp_) {
        const bool started = music_library_client_.FetchAsync(
            kMusicServerBaseUrl,
            [this](bool success, const std::vector<MusicPlayer::Track>& songs,
                   const std::string& fetch_error) {
                Schedule([this, success, songs, fetch_error]() {
                    if (success) {
                        music_library_retry_not_before_ms_ = 0;
                        music_library_last_error_.clear();
                        music_test_songs_ = songs;
                        music_library_list_ready_for_mcp_ = true;
                        ESP_LOGI(TAG, "MCP music library refreshed: %u song(s)",
                                 static_cast<unsigned>(music_test_songs_.size()));
                        if (pending_music_alarm_) {
                            const uint32_t reminder_id = pending_music_alarm_->id;
                            if (music_test_songs_.empty()) {
                                pending_music_alarm_.reset();
                                reminder_manager_.MarkPlaybackFailed(reminder_id);
                                reminder_retry_not_before_ms_ =
                                    NowMonotonicMs() + kReminderRetryDelayMs;
                                ESP_LOGW(TAG, "Music library is empty; music alarm %lu remains retryable",
                                         static_cast<unsigned long>(reminder_id));
                            } else {
                                ReminderTask alarm = std::move(*pending_music_alarm_);
                                pending_music_alarm_.reset();
                                StartMusicAlarm(alarm);
                            }
                        }
                    } else {
                        music_library_last_error_ = fetch_error.empty()
                            ? "音乐服务器暂时不可用。" : fetch_error;
                        music_library_retry_not_before_ms_ =
                            NowMonotonicMs() + 30 * 1000;
                        ESP_LOGW(TAG, "MCP music library refresh failed: %s",
                                 music_library_last_error_.c_str());
                        if (pending_music_alarm_) {
                            const uint32_t reminder_id = pending_music_alarm_->id;
                            pending_music_alarm_.reset();
                            reminder_manager_.MarkPlaybackFailed(reminder_id);
                            reminder_retry_not_before_ms_ =
                                NowMonotonicMs() + kReminderRetryDelayMs;
                        }
                    }
                });
            });
        if (!started && !music_library_client_.IsFetching()) {
            error = "无法启动曲库读取任务，请稍后重试。";
            return false;
        }

        CJsonUniquePtr root(cJSON_CreateObject());
        if (!root) {
            error = "无法创建曲库响应。";
            return false;
        }
        cJSON_AddStringToObject(root.get(), "status", "loading");
        cJSON_AddStringToObject(root.get(), "message",
                                "曲库读取请求正在进行。请勿重复调用；本次请求完成后，等待用户再次提出播放请求。");
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
        if (!encoded) {
            error = "无法编码曲库响应。";
            return false;
        }
        result = encoded.get();
        return true;
    }

    // Keep the last successful snapshot available for subsequent MCP calls.
    // Catalogue listing is paginated to keep each MQTT/MCP response bounded.
    // Named-song lookup remains capped at five candidates; query="*" remains random selection.
    CJsonUniquePtr root(cJSON_CreateObject());
    CJsonUniquePtr songs(cJSON_CreateArray());
    if (!root || !songs) {
        error = "无法创建曲库响应。";
        return false;
    }
    cJSON_AddStringToObject(root.get(), "status", "ready");
    cJSON_AddNumberToObject(root.get(), "count",
                             static_cast<double>(music_test_songs_.size()));

    auto add_song = [&songs, &error](const MusicPlayer::Track& track) -> bool {
        CJsonUniquePtr item(cJSON_CreateObject());
        if (!item) {
            error = "曲库响应内存不足。";
            return false;
        }
        cJSON_AddStringToObject(item.get(), "id", track.id.c_str());
        cJSON_AddStringToObject(item.get(), "title", track.title.c_str());
        cJSON_AddNumberToObject(item.get(), "duration_ms",
                                static_cast<double>(track.duration_ms));
        cJSON_AddItemToArray(songs.get(), item.release());
        return true;
    };

    if (!query.empty()) {
        auto ascii_lower = [](std::string value) {
            std::transform(value.begin(), value.end(), value.begin(),
                           [](unsigned char ch) {
                               return static_cast<char>(std::tolower(ch));
                           });
            return value;
        };
        const std::string normalized_query = ascii_lower(query);
        size_t matched_count = 0;
        const bool random_request = query == "*";
        size_t random_index = 0;
        if (random_request && !music_test_songs_.empty()) {
            const uint32_t bound = static_cast<uint32_t>(music_test_songs_.size());
            const uint32_t threshold = static_cast<uint32_t>(-bound) % bound;
            uint32_t random_value = 0;
            do {
                random_value = esp_random();
            } while (random_value < threshold);
            random_index = static_cast<size_t>(random_value % bound);
        }

        for (size_t i = 0; i < music_test_songs_.size(); ++i) {
            const auto& track = music_test_songs_[i];
            const bool matched = random_request
                ? i == random_index
                : ascii_lower(track.title).find(normalized_query) != std::string::npos;
            if (!matched) {
                continue;
            }
            ++matched_count;
            if (cJSON_GetArraySize(songs.get()) < 5 && !add_song(track)) {
                return false;
            }
        }
        cJSON_AddNumberToObject(root.get(), "matched", static_cast<double>(matched_count));
    } else {
        const size_t total = music_test_songs_.size();
        const size_t page_limit = static_cast<size_t>(std::max(1, std::min(limit, 10)));
        const size_t requested_offset = static_cast<size_t>(std::max(offset, 0));
        const size_t start = std::min(requested_offset, total);
        const size_t end = std::min(start + page_limit, total);
        for (size_t i = start; i < end; ++i) {
            if (!add_song(music_test_songs_[i])) {
                return false;
            }
        }
        cJSON_AddNumberToObject(root.get(), "offset", static_cast<double>(start));
        cJSON_AddNumberToObject(root.get(), "limit", static_cast<double>(page_limit));
        cJSON_AddNumberToObject(root.get(), "page",
                                static_cast<double>(start / page_limit + 1));
        const bool has_more = end < total;
        cJSON_AddBoolToObject(root.get(), "has_more", has_more);
        if (has_more) {
            cJSON_AddNumberToObject(root.get(), "next_offset", static_cast<double>(end));
        } else {
            cJSON_AddNullToObject(root.get(), "next_offset");
        }
    }
    cJSON_AddItemToObject(root.get(), "songs", songs.release());

    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded) {
        error = "无法编码曲库响应。";
        return false;
    }
    result = encoded.get();
    return true;
}

bool Application::MusicMcpControl(const std::string& action, const std::string& song_id,
                                 const std::string& song_ids, int repeat_count, bool loop,
                                 std::string& result, std::string& error) {
    if (action == "play") {
        if (music_test_songs_.empty()) {
            error = "曲库尚未加载，请先调用 self.music.list，等曲库读取完成后再播放。";
            return false;
        }
        if (repeat_count < 1 || repeat_count > 99 || (loop && repeat_count != 1)) {
            error = "repeat_count 必须为 1 到 99；无限循环时请使用 loop=true 且 repeat_count=1。";
            return false;
        }
        std::vector<std::string> requested_ids;
        if (!song_ids.empty()) {
            if (!song_id.empty()) {
                error = "song_id 和 song_ids 不能同时提供。";
                return false;
            }
            size_t begin = 0;
            while (begin <= song_ids.size()) {
                const size_t comma = song_ids.find(',', begin);
                const size_t finish = comma == std::string::npos ? song_ids.size() : comma;
                const std::string id = song_ids.substr(begin, finish - begin);
                if (id.empty() || requested_ids.size() >= 20) {
                    error = "song_ids 必须包含 1 到 20 个非空曲库 ID。";
                    return false;
                }
                requested_ids.push_back(id);
                if (comma == std::string::npos) break;
                begin = comma + 1;
            }
        } else if (!song_id.empty()) {
            requested_ids.push_back(song_id);
        } else {
            error = "action=play 时必须提供 song_id 或 song_ids。";
            return false;
        }
        std::unordered_set<std::string> unique_ids;
        std::vector<MusicPlayer::Track> plan;
        plan.reserve(requested_ids.size());
        for (const auto& id : requested_ids) {
            if (!unique_ids.insert(id).second) {
                error = "播放列表不能包含重复 song_id。";
                return false;
            }
            const auto it = std::find_if(music_test_songs_.begin(), music_test_songs_.end(),
                [&id](const MusicPlayer::Track& track) { return track.id == id; });
            if (it == music_test_songs_.end()) {
                error = "song_id 不在当前曲库中。请先调用 self.music.list 获取有效歌曲 ID。";
                return false;
            }
            plan.push_back(*it);
        }
        CJsonUniquePtr response(cJSON_CreateObject());
        if (!response) {
            error = "无法创建播放请求响应。";
            return false;
        }
        // An explicit single-song play request supersedes an unconfirmed recommendation.
        // Otherwise TryStartPendingMusic() remains blocked by recommendation_awaiting_confirmation_.
        if (recommendation_awaiting_confirmation_) {
            recommendation_awaiting_confirmation_ = false;
            recommendation_tracks_.clear();
            recommendation_index_ = 0;
            ESP_LOGI(TAG, "Explicit music play supersedes pending recommendation confirmation");
        }
        music_plan_tracks_ = std::move(plan);
        music_plan_index_ = 0;
        music_plan_repeat_count_ = repeat_count;
        music_plan_completed_rounds_ = 0;
        music_plan_current_track_retries_ = 0;
        music_plan_skipped_tracks_ = 0;
        music_plan_loop_ = loop;
        music_plan_active_ = true;
        pending_music_play_ = music_plan_tracks_.front();
        music_resume_after_interruption_ = false;
        if (music_player_.IsBusy() || music_player_.GetState() == MusicPlayer::State::kPaused) {
            const bool old_session_busy = music_player_.IsBusy();
            music_history_replaced_ = old_session_busy;
            music_player_.Stop();
            if (!old_session_busy) {
                music_preference_stats_manager_.OnNetworkFinished(
                    0, MusicPreferenceStatsManager::NetworkResult::kStopped,
                    NowUnixSeconds(), NowMonotonicMs());
                music_history_manager_.FinalizeActive("replaced", NowUnixSeconds(), NowMonotonicMs());
                music_history_replaced_ = false;
            }
        }
        const auto device_state = GetDeviceState();
        music_exit_after_tts_ = device_state != kDeviceStateIdle;
        music_exit_tts_started_ = device_state == kDeviceStateSpeaking;
        if (music_exit_tts_started_) ESP_LOGI(TAG, "Music request: assistant TTS is already in progress");
        TryStartPendingMusic();
        cJSON_AddBoolToObject(response.get(), "accepted", true);
        cJSON_AddStringToObject(response.get(), "action", "play");
        cJSON_AddNumberToObject(response.get(), "song_count", static_cast<double>(music_plan_tracks_.size()));
        cJSON_AddNumberToObject(response.get(), "repeat_count", repeat_count);
        cJSON_AddBoolToObject(response.get(), "loop", loop);
        cJSON_AddBoolToObject(response.get(), "queued", pending_music_play_.has_value());
        cJSON_AddStringToObject(response.get(), "message",
            pending_music_play_ ? "已接受播放计划，将在对话和提醒结束、设备空闲后开始。" : "已接受播放计划，正在启动。");
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(response.get()));
        if (!encoded) { error = "无法编码播放请求响应。"; return false; }
        result = encoded.get();
        return true;
    }
    if (action == "pause") {
        music_pause_reason_ = MusicHistoryManager::PauseReason::kUser;
        if (!music_player_.Pause()) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
            error = "当前没有正在播放或可暂停的音乐。";
            return false;
        }
        music_resume_after_interruption_ = false;
        result = R"({"accepted":true,"action":"pause","message":"已请求暂停，播放计划会保留。"})";
        return true;
    }
    if (action == "resume") {
        if (music_player_.GetState() != MusicPlayer::State::kPaused) {
            error = "当前没有已暂停且可续播的歌曲。"; return false;
        }
        if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
            pcm_tts_player_.IsBusy() || music_player_.IsBusy() ||
            pending_music_reminder_.has_value() || pending_music_alarm_.has_value() ||
            reminder_response_listening_ || reminder_repeat_task_.has_value()) {
            error = "设备当前忙碌，不能恢复音乐。请等对话或提醒结束后重试。"; return false;
        }
        music_resume_after_interruption_ = false;
        MusicResumeTest();
        result = R"({"accepted":true,"action":"resume","message":"已接受续播请求，原播放计划保持不变。"})";
        return true;
    }
    if (action == "stop") {
        const bool cancelled_pending = pending_music_play_.has_value();
        const bool had_plan = music_plan_active_;
        pending_music_play_.reset();
        music_plan_tracks_.clear();
        music_plan_index_ = 0;
        music_plan_completed_rounds_ = 0;
        music_plan_current_track_retries_ = 0;
        music_plan_skipped_tracks_ = 0;
        music_plan_repeat_count_ = 1;
        music_plan_loop_ = false;
        music_plan_active_ = false;
        music_resume_after_interruption_ = false;
        const auto state = music_player_.GetState();
        if (state == MusicPlayer::State::kIdle || state == MusicPlayer::State::kStopped ||
            state == MusicPlayer::State::kCompleted) {
            if (!cancelled_pending && !had_plan) { error = "当前没有正在播放、暂停或等待播放的歌曲。"; return false; }
            result = R"({"accepted":true,"action":"stop","message":"已取消整个播放计划。"})";
            return true;
        }
        const bool music_was_busy = music_player_.IsBusy();
        music_history_replaced_ = false;
        music_player_.Stop();
        if (!music_was_busy) {
            music_preference_stats_manager_.OnNetworkFinished(
                0, MusicPreferenceStatsManager::NetworkResult::kStopped,
                NowUnixSeconds(), NowMonotonicMs());
            music_history_manager_.FinalizeActive("stopped", NowUnixSeconds(), NowMonotonicMs());
        }
        result = R"({"accepted":true,"action":"stop","message":"已请求停止音乐并取消整个播放计划。"})";
        return true;
    }
    error = "不支持的 action。当前支持 play、pause、resume、stop。";
    return false;
}

bool Application::MusicMcpStatus(std::string& result, std::string& error) const {
    CJsonUniquePtr root(cJSON_CreateObject());
    if (!root) {
        error = "无法创建音乐状态响应。";
        return false;
    }
    const auto state = music_player_.GetState();
    const auto track = music_player_.GetCurrentTrack();
    cJSON_AddStringToObject(root.get(), "state", MusicPlayer::GetStateName(state));
    cJSON_AddBoolToObject(root.get(), "busy", music_player_.IsBusy());
    cJSON_AddNumberToObject(root.get(), "resume_offset_bytes",
                            static_cast<double>(music_player_.GetResumeOffsetBytes()));
    cJSON_AddBoolToObject(root.get(), "play_request_pending", pending_music_play_.has_value());
    cJSON_AddBoolToObject(root.get(), "plan_active", music_plan_active_);
    cJSON_AddNumberToObject(root.get(), "playlist_size", static_cast<double>(music_plan_tracks_.size()));
    cJSON_AddNumberToObject(root.get(), "current_track_index", static_cast<double>(music_plan_index_ + 1));
    cJSON_AddNumberToObject(root.get(), "completed_rounds", music_plan_completed_rounds_);
    cJSON_AddNumberToObject(root.get(), "current_track_retries", music_plan_current_track_retries_);
    cJSON_AddNumberToObject(root.get(), "skipped_tracks", static_cast<double>(music_plan_skipped_tracks_));
    cJSON_AddNumberToObject(root.get(), "repeat_count", music_plan_repeat_count_);
    cJSON_AddBoolToObject(root.get(), "loop", music_plan_loop_);
    if (pending_music_play_) {
        cJSON_AddStringToObject(root.get(), "pending_song_id", pending_music_play_->id.c_str());
        cJSON_AddStringToObject(root.get(), "pending_title", pending_music_play_->title.c_str());
    }
    if (!track.id.empty()) {
        cJSON_AddStringToObject(root.get(), "song_id", track.id.c_str());
        cJSON_AddStringToObject(root.get(), "title", track.title.c_str());
        cJSON_AddNumberToObject(root.get(), "duration_ms",
                                static_cast<double>(track.duration_ms));
        cJSON_AddNumberToObject(root.get(), "size_bytes",
                                static_cast<double>(track.size_bytes));
    }
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded) {
        error = "无法编码音乐状态响应。";
        return false;
    }
    result = encoded.get();
    return true;
}

bool Application::MusicMcpHistory(int limit, std::string& result, std::string& error) const {
    if (limit < 1 || limit > 100) {
        error = "limit 必须为 1 到 100。";
        return false;
    }
    if (!music_history_manager_.IsReady()) {
        error = "音乐历史存储不可用，提醒数据未受影响。";
        return false;
    }
    CJsonUniquePtr root(cJSON_CreateObject());
    cJSON* records = cJSON_CreateArray();
    if (!root || records == nullptr) {
        if (records != nullptr) cJSON_Delete(records);
        error = "无法创建音乐历史响应。";
        return false;
    }
    const auto latest = music_history_manager_.GetLatest(static_cast<size_t>(limit));
    for (auto it = latest.rbegin(); it != latest.rend(); ++it) {
        cJSON* item = cJSON_CreateObject();
        if (item == nullptr) {
            cJSON_Delete(records);
            error = "无法创建音乐历史记录。";
            return false;
        }
        cJSON_AddNumberToObject(item, "id", it->id);
        cJSON_AddStringToObject(item, "song_id", it->song_id.c_str());
        cJSON_AddStringToObject(item, "title", it->title.c_str());
        cJSON_AddNumberToObject(item, "started_at", static_cast<double>(it->started_at));
        cJSON_AddNumberToObject(item, "ended_at", static_cast<double>(it->ended_at));
        cJSON_AddNumberToObject(item, "duration_ms", static_cast<double>(it->duration_ms));
        cJSON_AddNumberToObject(item, "reminder_interruptions", it->reminder_interruptions);
        cJSON_AddNumberToObject(item, "conversation_interruptions", it->conversation_interruptions);
        cJSON_AddNumberToObject(item, "user_pauses", it->user_pauses);
        cJSON_AddStringToObject(item, "result", it->result.c_str());
        cJSON_AddItemToArray(records, item);
    }
    cJSON_AddNumberToObject(root.get(), "count", static_cast<double>(latest.size()));
    cJSON_AddNumberToObject(root.get(), "limit", limit);
    cJSON_AddItemToObject(root.get(), "records", records);
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(root.get()));
    if (!encoded) {
        error = "无法编码音乐历史响应。";
        return false;
    }
    result = encoded.get();
    return true;
}

bool Application::MusicMcpPreferences(const std::string& view, const std::string& period,
                                      int limit, std::string& result, std::string& error) const {
    return music_preference_stats_manager_.GetStats(view, period, limit, result, error);
}


bool Application::MusicMcpRecommend(const std::string& kind, int count, const std::string& action,
                                    std::string& result, std::string& error) {
    if (action == "cancel") {
        if (!recommendation_awaiting_confirmation_) {
            error = "当前没有等待许可的推荐歌单。";
            return false;
        }
        recommendation_awaiting_confirmation_ = false;
        recommendation_tracks_.clear();
        recommendation_index_ = 0;
        result = R"({"status":"cancelled"})";
        return true;
    }
    if (action == "confirm") {
        if (!recommendation_awaiting_confirmation_ || recommendation_tracks_.empty()) {
            error = "没有等待确认的推荐歌单，请先重新查询推荐歌曲。";
            return false;
        }
        const size_t confirmed_count = recommendation_tracks_.size();
        recommendation_awaiting_confirmation_ = false;
        recommendation_pending_ = true;
        const auto device_state = GetDeviceState();
        music_exit_after_tts_ = device_state != kDeviceStateIdle;
        music_exit_tts_started_ = device_state == kDeviceStateSpeaking;
        TryStartPendingRecommendation();
        cJSON* response = cJSON_CreateObject();
        if (response == nullptr) { error = "无法创建推荐播放确认结果。"; return false; }
        cJSON_AddStringToObject(response, "status", "confirmed");
        cJSON_AddNumberToObject(response, "selected_count", static_cast<double>(confirmed_count));
        CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(response));
        cJSON_Delete(response);
        if (!encoded) { error = "无法编码推荐播放确认结果。"; return false; }
        result = encoded.get();
        return true;
    }
    if (action != "prepare") {
        error = "action 必须为 prepare、confirm 或 cancel。";
        return false;
    }
    if (count < 1 || count > 100) {
        error = "count 必须为1到100；未指定数量时使用默认值3。";
        return false;
    }
    if (kind != "favorite" && kind != "recent" && kind != "time") {
        error = "kind 必须为 favorite、recent 或 time。";
        return false;
    }

    std::string recent_json;
    std::vector<std::pair<std::string, uint64_t>> ranked_titles;
    std::string time_slot_name;
    int time_slot_sample_count = 0;
    if (kind == "time") {
        if (!music_preference_stats_manager_.GetStats(
                "recent", "30d", 100, recent_json, error)) return false;
        CJsonUniquePtr recent(cJSON_Parse(recent_json.c_str()));
        const cJSON* records = recent ? cJSON_GetObjectItemCaseSensitive(recent.get(), "records") : nullptr;
        if (!cJSON_IsArray(records)) {
            error = "无法读取最近播放记录，不能按当前时段推荐歌曲。";
            return false;
        }

        const time_t now = time(nullptr);
        struct tm local_time {};
        if (localtime_r(&now, &local_time) == nullptr) {
            error = "无法读取设备本地时间，不能按当前时段推荐歌曲。";
            return false;
        }
        const int current_slot = local_time.tm_hour >= 6 && local_time.tm_hour < 9 ? 0 :
                                 local_time.tm_hour >= 9 && local_time.tm_hour < 12 ? 1 :
                                 local_time.tm_hour >= 12 && local_time.tm_hour < 18 ? 2 :
                                 local_time.tm_hour >= 18 && local_time.tm_hour < 22 ? 3 : 4;
        const char* slot_names[] = {
            "早晨 6:00-9:00", "上午 9:00-12:00", "下午 12:00-18:00",
            "晚上 18:00-22:00", "夜间 22:00-次日6:00"
        };
        time_slot_name = slot_names[current_slot];
        std::unordered_map<std::string, uint64_t> counts;
        const cJSON* record = nullptr;
        cJSON_ArrayForEach(record, records) {
            const cJSON* title = cJSON_GetObjectItemCaseSensitive(record, "title");
            const cJSON* played = cJSON_GetObjectItemCaseSensitive(record, "played_at");
            if (!cJSON_IsString(title) || title->valuestring == nullptr ||
                !cJSON_IsNumber(played)) continue;
            const time_t played_at = static_cast<time_t>(played->valuedouble);
            struct tm played_time {};
            if (localtime_r(&played_at, &played_time) == nullptr) continue;
            const int slot = played_time.tm_hour >= 6 && played_time.tm_hour < 9 ? 0 :
                             played_time.tm_hour >= 9 && played_time.tm_hour < 12 ? 1 :
                             played_time.tm_hour >= 12 && played_time.tm_hour < 18 ? 2 :
                             played_time.tm_hour >= 18 && played_time.tm_hour < 22 ? 3 : 4;
            if (slot != current_slot) continue;
            ++counts[title->valuestring];
            ++time_slot_sample_count;
        }
        for (const auto& entry : counts) ranked_titles.push_back(entry);
        std::sort(ranked_titles.begin(), ranked_titles.end(),
            [](const auto& left, const auto& right) {
                if (left.second != right.second) return left.second > right.second;
                return left.first < right.first;
            });
    } else {
        std::string ranking_json;
        if (!music_preference_stats_manager_.GetStats(
                "top", kind == "favorite" ? "all" : "30d", 100, ranking_json, error)) {
            return false;
        }
        CJsonUniquePtr ranking(cJSON_Parse(ranking_json.c_str()));
        const cJSON* ranked_songs = ranking ? cJSON_GetObjectItemCaseSensitive(ranking.get(), "songs") : nullptr;
        if (!cJSON_IsArray(ranked_songs)) {
            error = "无法读取歌曲偏好排名。";
            return false;
        }
        const cJSON* ranked = nullptr;
        cJSON_ArrayForEach(ranked, ranked_songs) {
            const cJSON* title = cJSON_GetObjectItemCaseSensitive(ranked, "title");
            const cJSON* count = cJSON_GetObjectItemCaseSensitive(ranked, "play_count");
            if (cJSON_IsString(title) && title->valuestring != nullptr) {
                ranked_titles.emplace_back(title->valuestring,
                    cJSON_IsNumber(count) ? static_cast<uint64_t>(count->valuedouble) : 0);
            }
        }
    }

    std::vector<DFPlayerTrackRef> local_tracks;
    std::string local_error;
    MusicIndexManager::GetAllTracks(local_tracks, local_error);

    std::unordered_map<std::string, std::pair<int64_t, bool>> latest_source;
    std::string ignored_error;
    if (recent_json.empty()) {
        music_preference_stats_manager_.GetStats("recent", "30d", 100, recent_json, ignored_error);
    }
    if (!recent_json.empty()) {
        CJsonUniquePtr recent(cJSON_Parse(recent_json.c_str()));
        const cJSON* records = recent ? cJSON_GetObjectItemCaseSensitive(recent.get(), "records") : nullptr;
        if (cJSON_IsArray(records)) {
            const cJSON* item = nullptr;
            cJSON_ArrayForEach(item, records) {
                const cJSON* title = cJSON_GetObjectItemCaseSensitive(item, "title");
                const cJSON* played = cJSON_GetObjectItemCaseSensitive(item, "played_at");
                const cJSON* source = cJSON_GetObjectItemCaseSensitive(item, "source");
                if (!cJSON_IsString(title) || !cJSON_IsNumber(played) ||
                    !cJSON_IsString(source)) continue;
                auto& latest = latest_source[title->valuestring];
                if (played->valuedouble > static_cast<double>(latest.first)) {
                    latest.first = static_cast<int64_t>(played->valuedouble);
                    latest.second = std::string(source->valuestring) == "tf_card";
                }
            }
        }
    }

    std::vector<RecommendedTrack> selected;
    int unavailable = 0;
    const size_t selection_limit = static_cast<size_t>(count);
    for (const auto& ranked_entry : ranked_titles) {
        if (selected.size() >= selection_limit) break;
        const std::string& title = ranked_entry.first;
        const auto network_it = std::find_if(music_test_songs_.begin(), music_test_songs_.end(),
            [&title](const MusicPlayer::Track& track) { return track.title == title; });
        DFPlayerTrackRef local_ref{};
        bool local_found = false;
        for (const auto& candidate : local_tracks) {
            std::string local_title;
            if (MusicIndexManager::GetTrackName(candidate.folder, candidate.track, local_title) &&
                local_title == title) {
                local_ref = candidate;
                local_found = true;
                break;
            }
        }
        const bool network_found = music_library_list_ready_for_mcp_ &&
                                   network_it != music_test_songs_.end();
        if (!network_found && !local_found) {
            ++unavailable;
            continue;
        }

        bool choose_local = local_found && !network_found;
        if (local_found && network_found) {
            const auto source_it = latest_source.find(title);
            choose_local = source_it != latest_source.end() && source_it->second.second;
        }
        RecommendedTrack item;
        item.local = choose_local;
        item.title = title;
        if (choose_local) {
            item.folder = local_ref.folder;
            item.track = local_ref.track;
        } else {
            item.network_track = *network_it;
        }
        selected.push_back(std::move(item));
    }

    CJsonUniquePtr local_status(cJSON_Parse(DFPlayerController::GetInstance().Status().c_str()));
    const cJSON* local_state = local_status
        ? cJSON_GetObjectItemCaseSensitive(local_status.get(), "player_reported_state") : nullptr;
    const bool local_busy = cJSON_IsString(local_state) && local_state->valuestring != nullptr &&
        (std::string(local_state->valuestring) == "playing" ||
         std::string(local_state->valuestring) == "paused");
    if (music_player_.IsBusy() || local_busy || music_plan_active_ || pending_music_play_ ||
        recommendation_active_ || recommendation_pending_) {
        error = "当前已有音乐播放或播放计划，请先结束当前播放再请求推荐歌曲。";
        return false;
    }

    if (selected.empty()) {
        recommendation_tracks_.clear();
        recommendation_index_ = 0;
        recommendation_awaiting_confirmation_ = false;
    } else {
        recommendation_tracks_ = std::move(selected);
        recommendation_index_ = 0;
        recommendation_pending_ = false;
        recommendation_active_ = false;
        recommendation_awaiting_confirmation_ = true;
    }

    CJsonUniquePtr response(cJSON_CreateObject());
    cJSON* songs = cJSON_CreateArray();
    if (!response || songs == nullptr) {
        if (songs != nullptr) cJSON_Delete(songs);
        error = "无法创建推荐播放响应。";
        return false;
    }
    for (const auto& item : recommendation_tracks_) {
        cJSON* song = cJSON_CreateObject();
        if (song == nullptr) {
            cJSON_Delete(songs);
            error = "无法创建推荐歌曲条目。";
            return false;
        }
        cJSON_AddStringToObject(song, "title", item.title.c_str());
        cJSON_AddStringToObject(song, "source", item.local ? "tf_card" : "network");
        cJSON_AddItemToArray(songs, song);
    }
    cJSON_AddStringToObject(response.get(), "kind", kind.c_str());
    if (kind == "time") {
        cJSON_AddStringToObject(response.get(), "time_slot", time_slot_name.c_str());
        cJSON_AddNumberToObject(response.get(), "time_slot_sample_count", time_slot_sample_count);
    }
    cJSON_AddNumberToObject(response.get(), "selected_count",
                            static_cast<double>(recommendation_tracks_.size()));
    cJSON_AddNumberToObject(response.get(), "unavailable_count", unavailable);
    cJSON_AddBoolToObject(response.get(), "awaiting_confirmation", recommendation_awaiting_confirmation_);
    cJSON_AddBoolToObject(response.get(), "queued", recommendation_pending_);
    cJSON_AddNumberToObject(response.get(), "requested_count", count);
    cJSON_AddStringToObject(response.get(), "message", recommendation_tracks_.empty()
        ? "没有找到可播放的匹配歌曲。"
        : "已选出歌曲，尚未播放；必须先向用户报出全部歌名并等待明确许可。");
    cJSON_AddItemToObject(response.get(), "songs", songs);
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(response.get()));
    if (!encoded) {
        error = "无法编码推荐播放响应。";
        return false;
    }
    result = encoded.get();
    return true;
}

bool Application::MusicMcpTimeStats(std::string& result, std::string& error) const {
    std::string recent_json;
    if (!music_preference_stats_manager_.GetStats("recent", "30d", 100,
                                                   recent_json, error)) return false;
    CJsonUniquePtr recent(cJSON_Parse(recent_json.c_str()));
    const cJSON* records = recent ? cJSON_GetObjectItemCaseSensitive(recent.get(), "records") : nullptr;
    if (!cJSON_IsArray(records) || cJSON_GetArraySize(records) == 0) {
        error = "最近30天没有可用于分析的有效播放记录。";
        return false;
    }

    struct Slot {
        const char* name;
        int count = 0;
        std::vector<std::pair<std::string, int>> songs;
    };
    Slot slots[] = {
        {"早晨 6:00-9:00"},
        {"上午 9:00-12:00"},
        {"下午 12:00-18:00"},
        {"晚上 18:00-22:00"},
        {"夜间 22:00-次日6:00"}
    };
    int valid_sample_count = 0;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, records) {
        const cJSON* title = cJSON_GetObjectItemCaseSensitive(item, "title");
        const cJSON* played = cJSON_GetObjectItemCaseSensitive(item, "played_at");
        if (!cJSON_IsString(title) || !cJSON_IsNumber(played)) continue;
        const time_t timestamp = static_cast<time_t>(played->valuedouble);
        struct tm local_time {};
        if (localtime_r(&timestamp, &local_time) == nullptr) continue;
        int slot_index = local_time.tm_hour >= 6 && local_time.tm_hour < 9 ? 0 :
                         local_time.tm_hour >= 9 && local_time.tm_hour < 12 ? 1 :
                         local_time.tm_hour >= 12 && local_time.tm_hour < 18 ? 2 :
                         local_time.tm_hour >= 18 && local_time.tm_hour < 22 ? 3 : 4;
        Slot& slot = slots[slot_index];
        ++valid_sample_count;
        ++slot.count;
        auto found = std::find_if(slot.songs.begin(), slot.songs.end(),
            [title](const auto& entry) { return entry.first == title->valuestring; });
        if (found == slot.songs.end()) slot.songs.emplace_back(title->valuestring, 1);
        else ++found->second;
    }

    int most_active = -1;
    CJsonUniquePtr response(cJSON_CreateObject());
    cJSON* slot_array = cJSON_CreateArray();
    if (!response || slot_array == nullptr) {
        if (slot_array != nullptr) cJSON_Delete(slot_array);
        error = "无法创建听歌时间统计响应。";
        return false;
    }
    for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); ++i) {
        Slot& slot = slots[i];
        if (most_active < 0 || slot.count > slots[most_active].count) most_active = static_cast<int>(i);
        std::stable_sort(slot.songs.begin(), slot.songs.end(),
            [](const auto& a, const auto& b) { return a.second > b.second; });
        cJSON* entry = cJSON_CreateObject();
        cJSON* top_songs = cJSON_CreateArray();
        if (entry == nullptr || top_songs == nullptr) {
            if (entry != nullptr) cJSON_Delete(entry);
            if (top_songs != nullptr) cJSON_Delete(top_songs);
            cJSON_Delete(slot_array);
            error = "无法创建听歌时间段条目。";
            return false;
        }
        for (size_t j = 0; j < slot.songs.size() && j < 3; ++j) {
            cJSON* song = cJSON_CreateObject();
            if (song == nullptr) continue;
            cJSON_AddStringToObject(song, "title", slot.songs[j].first.c_str());
            cJSON_AddNumberToObject(song, "play_count", slot.songs[j].second);
            cJSON_AddItemToArray(top_songs, song);
        }
        cJSON_AddStringToObject(entry, "time_slot", slot.name);
        cJSON_AddNumberToObject(entry, "play_count", slot.count);
        cJSON_AddItemToObject(entry, "top_songs", top_songs);
        cJSON_AddItemToArray(slot_array, entry);
    }
    cJSON_AddNumberToObject(response.get(), "sample_size", valid_sample_count);
    cJSON_AddNumberToObject(response.get(), "period_days", 30);
    cJSON_AddStringToObject(response.get(), "sample_scope",
                            "最近30天最多100条有效播放记录；仅代表当前样本，不代表全部历史或稳定习惯");
    cJSON_AddStringToObject(response.get(), "most_active_time_slot",
                            most_active >= 0 ? slots[most_active].name : "unknown");
    cJSON_AddItemToObject(response.get(), "time_slots", slot_array);
    CJsonStringUniquePtr encoded(cJSON_PrintUnformatted(response.get()));
    if (!encoded) {
        error = "无法编码听歌时间统计响应。";
        return false;
    }
    result = encoded.get();
    return true;
}

void Application::TryStartPendingRecommendation() {
    if (!recommendation_pending_ || recommendation_active_ ||
        GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        pcm_tts_player_.IsBusy() || music_player_.IsBusy() ||
        pending_music_reminder_.has_value() || pending_music_alarm_.has_value() ||
        pending_reminder_after_chime_.has_value() || reminder_response_listening_ ||
        reminder_repeat_task_.has_value()) return;

    ReminderTask due_task;
    if (reminder_manager_.TakeNextDueTask(due_task)) {
        pending_music_reminder_ = due_task;
        return;
    }
    if (pending_music_play_ || music_plan_active_) return;

    while (recommendation_index_ < recommendation_tracks_.size()) {
        const RecommendedTrack track = recommendation_tracks_[recommendation_index_];
        if (track.local) {
            recommendation_local_started_ = false;
            const std::string response = DFPlayerController::GetInstance().PlayFolder(
                track.folder, track.track);
            CJsonUniquePtr parsed(cJSON_Parse(response.c_str()));
            const cJSON* status = parsed ? cJSON_GetObjectItemCaseSensitive(parsed.get(), "status") : nullptr;
            if (cJSON_IsString(status) && std::string(status->valuestring) == "sent") {
                recommendation_active_ = true;
                recommendation_pending_ = false;
                return;
            }
            ESP_LOGW(TAG, "Recommended TF-card track unavailable; skipping without source fallback: %s",
                     track.title.c_str());
            ++recommendation_index_;
            continue;
        }

        audio_service_.EnableVoiceProcessing(false);
        const bool started = music_player_.Play(kMusicServerBaseUrl, track.network_track,
            [this, track](uint32_t id, MusicPlayer::Result playback_result) {
                const int64_t finished_unix = NowUnixSeconds();
                const uint64_t finished_monotonic = NowMonotonicMs();
                auto stats_result = MusicPreferenceStatsManager::NetworkResult::kFailed;
                if (playback_result == MusicPlayer::Result::kPaused) stats_result = MusicPreferenceStatsManager::NetworkResult::kPaused;
                else if (playback_result == MusicPlayer::Result::kCompleted) stats_result = MusicPreferenceStatsManager::NetworkResult::kCompleted;
                else if (playback_result == MusicPlayer::Result::kStopped) stats_result = MusicPreferenceStatsManager::NetworkResult::kStopped;
                music_preference_stats_manager_.OnNetworkFinished(id, stats_result,
                                                                   finished_unix, finished_monotonic);
                Schedule([this, id, playback_result, track, finished_unix, finished_monotonic]() {
                    HandleMusicSessionFinished(id, playback_result, track.network_track,
                                               finished_unix, finished_monotonic);
                });
            },
            [this, track](uint32_t id, const MusicPlayer::Track& started_track) {
                const MusicPlayer::Track copy = started_track;
                const int64_t started_unix = NowUnixSeconds();
                const uint64_t started_monotonic = NowMonotonicMs();
                music_preference_stats_manager_.OnNetworkStarted(
                    id, copy.title, copy.duration_ms, false, started_unix, started_monotonic);
                Schedule([this, copy, started_unix, started_monotonic]() {
                    music_history_manager_.OnPlaybackStarted(copy, started_unix, started_monotonic);
                });
            });
        if (started) {
            recommendation_active_ = true;
            recommendation_pending_ = false;
            return;
        }
        ESP_LOGW(TAG, "Recommended network track unavailable; skipping without source fallback: %s",
                 track.title.c_str());
        ++recommendation_index_;
    }

    recommendation_pending_ = false;
    recommendation_active_ = false;
    recommendation_awaiting_confirmation_ = false;
    recommendation_local_started_ = false;
    recommendation_tracks_.clear();
    recommendation_index_ = 0;
    TryStartPendingMusic();
}

void Application::HandleRecommendedLocalEvent(int event_type, uint8_t folder, uint16_t track) {
    if (!recommendation_active_ || recommendation_index_ >= recommendation_tracks_.size()) return;
    const RecommendedTrack& current = recommendation_tracks_[recommendation_index_];
    if (!current.local || current.folder != folder || current.track != track) return;
    if (event_type == static_cast<int>(DFPlayerController::PlaybackEventType::kStarted)) {
        recommendation_local_started_ = true;
        return;
    }
    if (!recommendation_local_started_) return;
    if (event_type == static_cast<int>(DFPlayerController::PlaybackEventType::kCompleted)) {
        recommendation_active_ = false;
        recommendation_local_started_ = false;
        recommendation_pending_ = true;
        ++recommendation_index_;
        TryStartPendingRecommendation();
    } else if (event_type == static_cast<int>(DFPlayerController::PlaybackEventType::kStopped)) {
        recommendation_active_ = false;
        recommendation_local_started_ = false;
        recommendation_pending_ = false;
        recommendation_awaiting_confirmation_ = false;
        recommendation_tracks_.clear();
        recommendation_index_ = 0;
        TryStartPendingMusic();
    }
}

void Application::StartPcmTtsTest(bool use_azure) {
    Schedule([this, use_azure]() {
        if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
            pcm_tts_player_.IsBusy()) {
            ESP_LOGW(TAG, "PCM TTS test ignored: device is busy");
            return;
        }

        // Test either provider through the same PCM playback path used by reminders.
        PcmTtsPlayer::ChunkReader reader = [this, use_azure](std::vector<uint8_t>& chunk) {
            return use_azure ? azure_tts_source_.Read(chunk) : baidu_tts_source_.Read(chunk);
        };
        PcmTtsPlayer::PrepareCallback prepare = [this, use_azure]() {
            if (use_azure) {
                return azure_tts_source_.Open(kPcmTtsSelfTestText);
            }
            return baidu_tts_source_.Open(kPcmTtsSelfTestText);
        };
        PcmTtsPlayer::CloseCallback close = [this, use_azure]() {
            if (use_azure) {
                azure_tts_source_.Close();
            } else {
                baidu_tts_source_.Close();
            }
        };
        active_tts_is_azure_ = use_azure;
        const char* provider_name = use_azure ? "azure speech tts test" : "baidu tts test";
        if (!StartPcmTtsSession(provider_name, kBaiduTtsSampleRate, kBaiduTtsChannels,
                                std::move(reader), std::move(prepare), std::move(close))) {
            active_tts_is_azure_ = false;
            ESP_LOGE(TAG, "Failed to start the %s", provider_name);
        }
    });
}

bool Application::StartPcmTtsSession(const char* source, int sample_rate, int channels,
                                     PcmTtsPlayer::ChunkReader reader,
                                     PcmTtsPlayer::PrepareCallback prepare,
                                     PcmTtsPlayer::CloseCallback close) {
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        pcm_tts_player_.IsBusy() || music_player_.IsBusy()) {
        ESP_LOGW(TAG, "PCM TTS (%s) ignored: device is not idle", source);
        return false;
    }

    auto& board = Board::GetInstance();
    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    // Drop microphone audio and any Opus tail left from a previous conversation: the shared
    // playback queue must belong to the PCM session alone (§9.5). The Speaking state handler
    // skips its own ResetDecoder() while the session is busy, so this is the only reset.
    while (audio_service_.PopPacketFromSendQueue()) {
    }
    audio_service_.ResetDecoder();

    if (!SetDeviceState(kDeviceStateSpeaking)) {
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return false;
    }

    const uint32_t session_id = pcm_tts_player_.Start(
        sample_rate, channels, std::move(reader),
        [this](uint32_t id, PcmTtsPlayer::Error error) { HandlePcmTtsFinished(id, error); },
        std::move(prepare), std::move(close));
    if (session_id == 0) {
        ESP_LOGE(TAG, "PCM TTS (%s): player refused to start", source);
        SetDeviceState(kDeviceStateIdle);
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return false;
    }

    pcm_tts_session_id_ = session_id;
    // Cleared by default: only a reminder sets it, so the self test never feeds a task.
    pcm_tts_reminder_id_ = 0;
    pcm_tts_dropped_packets_.store(0);
    board.GetDisplay()->SetChatMessage("assistant", "");
    ESP_LOGI(TAG, "PCM TTS (%s) session %lu started: %d Hz / %d channel", source,
             static_cast<unsigned long>(session_id), sample_rate, channels);
    return true;
}

bool Application::StopPcmTts(const char* reason) {
    if (!pcm_tts_player_.IsBusy()) {
        return false;
    }
    ESP_LOGI(TAG, "Stopping PCM TTS session %lu: %s",
             static_cast<unsigned long>(pcm_tts_player_.session_id()), reason);
    // Tell the source first: it flips an atomic generation counter, so a blocked token or body
    // read returns without touching the transport from this (main) task.
    if (active_tts_is_azure_) {
        azure_tts_source_.Cancel();
    } else {
        baidu_tts_source_.Cancel();
    }
    // Cancels on the player's worker task; the worker reports kCancelled through
    // HandlePcmTtsFinished(), which restores the idle state if we leave it Speaking here.
    pcm_tts_player_.Stop();
    audio_service_.ResetDecoder();
    auto& board = Board::GetInstance();
    board.GetDisplay()->SetChatMessage("assistant", "");
    board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    if (GetDeviceState() == kDeviceStateSpeaking) {
        SetDeviceState(kDeviceStateIdle);
    }
    return true;
}

void Application::HandleReminderTick() {
    // Settle first: a task whose trigger time passed while the device was busy becomes due here.
    reminder_manager_.MarkDueTasks();

    // When two same-schedule tasks form "speak, then play music", claim the music task while
    // the spoken reminder owns the response channel. The music action is independent of whether
    // the user explicitly completes the spoken task.
    if (reminder_response_listening_ && !pending_music_alarm_) {
        ReminderTask music_followup;
        if (reminder_manager_.TakeDueMusicFollowup(music_followup)) {
            pending_music_alarm_ = music_followup;
            compound_music_deadline_ms_ = NowMonotonicMs() + 90 * 1000;
            ESP_LOGI(TAG,
                     "Queued compound music reminder %lu; response channel may remain open for at most 90 seconds",
                     static_cast<unsigned long>(music_followup.id));
        }
    }

    // A successful reminder utterance remains active until the model explicitly resolves it.
    // Silence never expires the listening session; only a detected utterance gets a processing deadline.
    ReminderTask awaiting_response;
    const bool has_awaiting_response =
        reminder_manager_.GetAwaitingResponseTask(awaiting_response);
    if (reminder_response_listening_) {
        const auto state = GetDeviceState();
        const uint64_t now = NowMonotonicMs();
        if (state == kDeviceStateListening && !audio_service_.IsVoiceDetected() &&
            pending_music_alarm_ && compound_music_deadline_ms_ != 0 &&
            now >= compound_music_deadline_ms_) {
            ESP_LOGI(TAG, "Compound reminder response window ended; handing off to scheduled music");
            if (protocol_) protocol_->SendStopListening();
            reminder_response_listening_ = false;
            reminder_response_resolution_pending_ = false;
            reminder_response_deadline_ms_ = 0;
            compound_music_deadline_ms_ = 0;
            SetDeviceState(kDeviceStateIdle);
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            return;
        }
        if (state == kDeviceStateListening && has_awaiting_response) {
            if (audio_service_.IsVoiceDetected()) {
                // Refresh only while the user is speaking. After speech stops, the server gets
                // the full processing window; silence before any new speech never expires the
                // reminder response session.
                reminder_response_deadline_ms_ = now + kReminderResponseProcessingTimeoutMs;
            } else if (reminder_response_deadline_ms_ != 0 &&
                       now >= reminder_response_deadline_ms_) {
                ESP_LOGW(TAG, "Reminder %lu response processing timed out",
                         static_cast<unsigned long>(awaiting_response.id));
                if (!reminder_manager_.RetryAwaitingResponse(awaiting_response.id,
                                                            kReminderRetryDelayMs)) {
                    ESP_LOGW(TAG, "Reminder %lu paused after two processing retries",
                             static_cast<unsigned long>(awaiting_response.id));
                }
                reminder_response_listening_ = false;
                reminder_response_resolution_pending_ = false;
                reminder_response_deadline_ms_ = 0;
                SetDeviceState(kDeviceStateIdle);
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            }
        } else if (state == kDeviceStateListening && !has_awaiting_response) {
            // The model has resolved the task but has not started its spoken acknowledgement yet.
            // Start a separate grace period; tts/start cancels this guard.
            if (!reminder_response_resolution_pending_) {
                reminder_response_resolution_pending_ = true;
                reminder_response_deadline_ms_ = now + kReminderResponseProcessingTimeoutMs;
            } else if (reminder_response_deadline_ms_ != 0 && now >= reminder_response_deadline_ms_) {
                reminder_response_listening_ = false;
                reminder_response_resolution_pending_ = false;
                reminder_response_deadline_ms_ = 0;
                if (protocol_) protocol_->SendStopListening();
                SetDeviceState(kDeviceStateIdle);
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            }
        } else if (state == kDeviceStateSpeaking || state == kDeviceStateConnecting) {
            reminder_response_deadline_ms_ = 0;
        } else if (state == kDeviceStateIdle) {
            // Listening was closed unexpectedly (for example, a network interruption).
            if (has_awaiting_response) {
                reminder_manager_.DeferAwaitingResponse(awaiting_response.id, kReminderRetryDelayMs);
            }
            reminder_response_listening_ = false;
            reminder_response_resolution_pending_ = false;
            reminder_response_deadline_ms_ = 0;
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        }
    }

    // Never talk over a conversation, a notification or another utterance. The task stays due, so
    // nothing is lost by skipping it here.
    if (reminder_repeat_task_ || GetDeviceState() != kDeviceStateIdle ||
        notify_player_.IsBusy() || pcm_tts_player_.IsBusy()) {
        return;
    }
    if (NowMonotonicMs() < reminder_retry_not_before_ms_) {
        return;
    }
    if (pending_music_alarm_) {
        TryStartPendingMusicAlarm();
        return;
    }

    // A due reminder takes priority over test music. Pause music first and wait for its
    // drain-confirmed callback before starting the reminder PCM/chime path.
    if (pending_music_reminder_) {
        if (music_player_.IsBusy()) {
            return;
        }
        ReminderTask task = std::move(*pending_music_reminder_);
        pending_music_reminder_.reset();
        StartReminderPlayback(task);
        return;
    }

    ReminderTask task;
    if (!reminder_manager_.TakeNextDueTask(task)) {
        // The response session can be cleared by a timeout/server-close path without another
        // DeviceState transition. Resume only after confirming no due reminder is waiting.
        if (GetDeviceState() == kDeviceStateIdle && music_resume_after_interruption_ &&
            !pending_music_reminder_ && !reminder_repeat_task_ && !reminder_response_listening_ &&
            music_player_.GetState() == MusicPlayer::State::kPaused) {
            MusicResumeTest();
        }
        // Retry a queued new-track request after any transient startup failure.
        TryStartPendingMusic();
        return;
    }
    if (music_player_.IsBusy()) {
        pending_music_reminder_ = task;
        // A due reminder takes priority over a wake-word event detected in the same drain window.
        pending_music_wake_word_.clear();
        audio_service_.EnableWakeWordDetection(false);
        music_pause_reason_ = MusicHistoryManager::PauseReason::kReminder;
        if (!music_player_.Pause()) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
            ESP_LOGW(TAG, "Could not pause music for due reminder %lu",
                     static_cast<unsigned long>(task.id));
        } else {
            music_resume_after_interruption_ = true;
            ESP_LOGI(TAG, "Pausing music before due reminder %lu",
                     static_cast<unsigned long>(task.id));
        }
        return;
    }
    StartReminderPlayback(task);
}

bool Application::StartReminderPlayback(const ReminderTask& task) {
    const uint32_t id = task.id;
    ESP_LOGI(TAG, "Queuing reminder %lu", static_cast<unsigned long>(id));

    // Claim the task before playing the built-in prompt so the next clock tick cannot start it again.
    reminder_manager_.MarkPlaying(id);
    // A scheduled music reminder is one composite task: announce its saved text twice, then
    // automatically start either the network song or the specified TF-card track.
    reminder_repeat_task_ = task;
    reminder_second_pass_ = false;

    // Reuse Xiaozhi's built-in popup Ding. The playback-drained event starts TTS only after
    // the OGG sound has completely left the shared audio output queue.
    pending_reminder_after_chime_ = task;
    // Reminders preempt the independent DFPlayer speaker. Do not stop it from generic PCM TTS.
    const std::string local_stop_result = DFPlayerController::GetInstance().Stop();
    ESP_LOGI(TAG, "DFPlayer reminder preemption: %s", local_stop_result.c_str());
    audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
    return true;
}

bool Application::StartTfCardAlarm(const ReminderTask& task) {
    const auto current_tasks = reminder_manager_.ListReminders(true);
    const auto current_task = std::find_if(current_tasks.begin(), current_tasks.end(),
        [&task](const ReminderTask& candidate) { return candidate.id == task.id; });
    if (current_task == current_tasks.end() || current_task->state != ReminderState::kPlaying) {
        ESP_LOGW(TAG, "TF-card music reminder %lu is no longer active; skipping playback",
                 static_cast<unsigned long>(task.id));
        return false;
    }
    if (task.action != ReminderAction::kPlayTfMusic || task.tf_folder < 1 ||
        task.tf_folder > 99 || task.tf_track < 1 || task.tf_track > 255) {
        ESP_LOGE(TAG, "TF-card music reminder %lu has invalid folder/track (%d/%d)",
                 static_cast<unsigned long>(task.id), task.tf_folder, task.tf_track);
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        return false;
    }
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        pcm_tts_player_.IsBusy()) {
        ESP_LOGW(TAG, "TF-card music reminder %lu deferred because reminder audio is not idle",
                 static_cast<unsigned long>(task.id));
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        return false;
    }

    auto& player = DFPlayerController::GetInstance();
    player.SetNextPlaybackStatsExcluded(true);
    const std::string response = player.PlayFolder(
        static_cast<uint8_t>(task.tf_folder), static_cast<uint8_t>(task.tf_track));
    CJsonUniquePtr root(cJSON_Parse(response.c_str()));
    const cJSON* status = root ? cJSON_GetObjectItem(root.get(), "status") : nullptr;
    const bool command_sent = cJSON_IsString(status) && status->valuestring != nullptr &&
                              std::strcmp(status->valuestring, "sent") == 0;
    if (!command_sent) {
        player.SetNextPlaybackStatsExcluded(false);
        ESP_LOGW(TAG, "TF-card music reminder %lu could not start folder=%02d track=%03d: %s",
                 static_cast<unsigned long>(task.id), task.tf_folder, task.tf_track,
                 response.c_str());
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        return false;
    }

    std::string completion_error;
    if (!reminder_manager_.CompleteAutomaticAction(task.id, completion_error)) {
        if (completion_error == "not-found" || completion_error == "invalid-state") {
            ESP_LOGW(TAG, "TF-card music reminder %lu was cancelled or changed after command send; stopping DFPlayer",
                     static_cast<unsigned long>(task.id));
            player.Stop();
            return false;
        }
        ESP_LOGE(TAG, "TF-card music command sent for reminder %lu but completion persistence failed: %s",
                 static_cast<unsigned long>(task.id), completion_error.c_str());
    }
    reminder_retry_not_before_ms_ = 0;
    ESP_LOGI(TAG, "TF-card music reminder %lu dispatched: folder=%02d track=%03d (UART command accepted; audio output is not acoustically verified)",
             static_cast<unsigned long>(task.id), task.tf_folder, task.tf_track);
    return true;
}

bool Application::StartMusicAlarm(const ReminderTask& task) {
    const auto current_tasks = reminder_manager_.ListReminders(true);
    const auto current_task = std::find_if(current_tasks.begin(), current_tasks.end(),
        [&task](const ReminderTask& candidate) { return candidate.id == task.id; });
    if (current_task == current_tasks.end() || current_task->state != ReminderState::kPlaying) {
        ESP_LOGW(TAG, "Music alarm %lu is no longer active; skipping playback",
                 static_cast<unsigned long>(task.id));
        return false;
    }
    if (task.action != ReminderAction::kPlayMusic || task.song_id.empty()) {
        ESP_LOGE(TAG, "Reminder %lu has an invalid music action",
                 static_cast<unsigned long>(task.id));
        reminder_manager_.MarkPlaybackFailed(task.id);
        return false;
    }
    if (GetDeviceState() != kDeviceStateIdle || notify_player_.IsBusy() ||
        pcm_tts_player_.IsBusy() || pending_reminder_after_chime_.has_value() ||
        reminder_repeat_task_.has_value() || reminder_response_listening_) {
        pending_music_alarm_ = task;
        ESP_LOGI(TAG, "Music alarm %lu deferred until the shared audio channel is idle",
                 static_cast<unsigned long>(task.id));
        return true;
    }
    if (music_player_.IsBusy()) {
        pending_music_alarm_ = task;
        music_pause_reason_ = MusicHistoryManager::PauseReason::kReminder;
        music_resume_after_interruption_ = false;
        if (!music_player_.Pause()) {
            music_pause_reason_ = MusicHistoryManager::PauseReason::kNone;
        }
        ESP_LOGI(TAG, "Music alarm %lu is pausing the current track before taking over",
                 static_cast<unsigned long>(task.id));
        return true;
    }
    if (music_test_songs_.empty()) {
        pending_music_alarm_ = task;
        if (music_library_client_.IsFetching()) {
            ESP_LOGI(TAG, "Music alarm %lu is waiting for the in-flight library request",
                     static_cast<unsigned long>(task.id));
            return true;
        }
        const bool fetch_started = music_library_client_.FetchAsync(
            kMusicServerBaseUrl,
            [this](bool success, const std::vector<MusicPlayer::Track>& songs,
                   const std::string& fetch_error) {
                Schedule([this, success, songs, fetch_error]() {
                    if (success) {
                        music_test_songs_ = songs;
                        music_library_list_ready_for_mcp_ = true;
                        music_library_retry_not_before_ms_ = 0;
                        music_library_last_error_.clear();
                        ESP_LOGI(TAG, "Music alarm library loaded: %u song(s)",
                                 static_cast<unsigned>(music_test_songs_.size()));
                        if (pending_music_alarm_) {
                            const uint32_t reminder_id = pending_music_alarm_->id;
                            if (music_test_songs_.empty()) {
                                pending_music_alarm_.reset();
                                reminder_manager_.MarkPlaybackFailed(reminder_id);
                                reminder_retry_not_before_ms_ =
                                    NowMonotonicMs() + kReminderRetryDelayMs;
                                ESP_LOGW(TAG, "Music library is empty; music alarm %lu remains retryable",
                                         static_cast<unsigned long>(reminder_id));
                            } else {
                                ReminderTask alarm = std::move(*pending_music_alarm_);
                                pending_music_alarm_.reset();
                                StartMusicAlarm(alarm);
                            }
                        }
                    } else {
                        ESP_LOGW(TAG, "Music alarm library load failed: %s", fetch_error.c_str());
                        if (pending_music_alarm_) {
                            const uint32_t reminder_id = pending_music_alarm_->id;
                            pending_music_alarm_.reset();
                            reminder_manager_.MarkPlaybackFailed(reminder_id);
                            reminder_retry_not_before_ms_ =
                                NowMonotonicMs() + kReminderRetryDelayMs;
                        }
                    }
                });
            });
        if (fetch_started || music_library_client_.IsFetching()) {
            ESP_LOGI(TAG, "Music alarm %lu is waiting for the music library",
                     static_cast<unsigned long>(task.id));
            return true;
        }
        pending_music_alarm_.reset();
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        ESP_LOGW(TAG, "Could not start music library load for alarm %lu",
                 static_cast<unsigned long>(task.id));
        return false;
    }
    const auto it = std::find_if(music_test_songs_.begin(), music_test_songs_.end(),
        [&task](const MusicPlayer::Track& track) { return track.id == task.song_id; });
    if (it == music_test_songs_.end()) {
        ESP_LOGE(TAG, "Music alarm %lu song_id %s is not present in the loaded library",
                 static_cast<unsigned long>(task.id), task.song_id.c_str());
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        return false;
    }
    if (music_player_.IsBusy()) {
        ESP_LOGW(TAG, "Music alarm %lu deferred because the music player is still busy",
                 static_cast<unsigned long>(task.id));
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        return false;
    }

    const MusicPlayer::Track track = *it;

    // A music alarm takes over the single music channel. Do not resume a track that was
    // paused for this reminder, and do not let an older user playlist continue afterward.
    music_resume_after_interruption_ = false;
    pending_music_play_.reset();
    music_plan_tracks_.clear();
    music_plan_index_ = 0;
    music_plan_repeat_count_ = 1;
    music_plan_completed_rounds_ = 0;
    music_plan_current_track_retries_ = 0;
    music_plan_skipped_tracks_ = 0;
    music_plan_loop_ = false;
    music_plan_active_ = false;
    const bool replacing_paused_track =
        music_player_.GetState() == MusicPlayer::State::kPaused;

    music_alarm_reminder_id_ = task.id;
    music_alarm_started_ = false;
    audio_service_.EnableVoiceProcessing(false);
    const bool accepted = music_player_.Play(kMusicServerBaseUrl, track,
        [this, track, reminder_id = task.id](uint32_t session_id,
                                             MusicPlayer::Result playback_result) {
            const int64_t finished_unix = NowUnixSeconds();
            const uint64_t finished_monotonic = NowMonotonicMs();
            Schedule([this, session_id, playback_result, track, finished_unix,
                      finished_monotonic, reminder_id]() {
                HandleMusicSessionFinished(session_id, playback_result, track, finished_unix,
                                           finished_monotonic);
                if (music_alarm_reminder_id_ == reminder_id) {
                    if (!music_alarm_started_) {
                        reminder_manager_.MarkPlaybackFailed(reminder_id);
                        reminder_retry_not_before_ms_ =
                            NowMonotonicMs() + kReminderRetryDelayMs;
                        ESP_LOGW(TAG, "Music alarm %lu failed before playback started",
                                 static_cast<unsigned long>(reminder_id));
                    }
                    music_alarm_reminder_id_ = 0;
                    music_alarm_started_ = false;
                }
            });
        },
        [this, reminder_id = task.id](
            uint32_t session_id, const MusicPlayer::Track& started_track) {
            const MusicPlayer::Track track_copy = started_track;
            const int64_t started_unix = NowUnixSeconds();
            const uint64_t started_monotonic = NowMonotonicMs();
            Schedule([this, reminder_id, session_id, track_copy, started_unix,
                      started_monotonic]() {
                if (music_alarm_reminder_id_ != reminder_id) {
                    ESP_LOGW(TAG, "Ignoring stale music alarm start callback for reminder %lu",
                             static_cast<unsigned long>(reminder_id));
                    return;
                }
                music_history_manager_.OnPlaybackStarted(track_copy, started_unix,
                                                          started_monotonic);
                ESP_LOGI(TAG, "Music alarm PCM playback started: reminder=%lu session=%lu song=%s",
                         static_cast<unsigned long>(reminder_id),
                         static_cast<unsigned long>(session_id), track_copy.id.c_str());
                std::string completion_error;
                if (!reminder_manager_.CompleteAutomaticAction(reminder_id, completion_error)) {
                    if (completion_error == "not-found" || completion_error == "invalid-state") {
                        ESP_LOGW(TAG, "Music alarm %lu was cancelled or changed before playback start; stopping its track",
                                 static_cast<unsigned long>(reminder_id));
                        music_player_.Stop();
                        return;
                    }
                    ESP_LOGE(TAG, "Music alarm %lu started but reminder completion was not persisted: %s",
                             static_cast<unsigned long>(reminder_id), completion_error.c_str());
                    // The manager keeps its runtime completion, while the durable kPlaying
                    // state will be re-armed on the next boot (at-least-once recovery).
                }
                music_alarm_started_ = true;
            });
        });
    if (!accepted) {
        music_alarm_reminder_id_ = 0;
        music_alarm_started_ = false;
        if (replacing_paused_track &&
            music_player_.GetState() == MusicPlayer::State::kError) {
            music_preference_stats_manager_.OnNetworkFinished(
                0, MusicPreferenceStatsManager::NetworkResult::kStopped,
                NowUnixSeconds(), NowMonotonicMs());
            music_history_manager_.FinalizeActive("replaced", NowUnixSeconds(), NowMonotonicMs());
        }
        if (music_player_.GetState() == MusicPlayer::State::kError) {
            music_history_manager_.OnPlaybackFinished(
                track, MusicPlayer::Result::kTaskCreateFailed, NowUnixSeconds(), NowMonotonicMs());
        }
        reminder_manager_.MarkPlaybackFailed(task.id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        ESP_LOGW(TAG, "Music player rejected music alarm %lu",
                 static_cast<unsigned long>(task.id));
        return false;
    }

    if (replacing_paused_track) {
        music_preference_stats_manager_.OnNetworkFinished(
            0, MusicPreferenceStatsManager::NetworkResult::kStopped,
            NowUnixSeconds(), NowMonotonicMs());
        music_history_manager_.FinalizeActive("replaced", NowUnixSeconds(), NowMonotonicMs());
    }
    ESP_LOGI(TAG, "Accepted music alarm %lu: %s (%s)",
             static_cast<unsigned long>(task.id), track.title.c_str(), track.id.c_str());
    return true;
}

bool Application::StartReminderTts(const ReminderTask& task) {
    const uint32_t id = task.id;
    const std::string text = task.text;
    ESP_LOGI(TAG, "Speaking reminder %lu", static_cast<unsigned long>(id));

    // Provider selection is persisted in the reminder namespace; Baidu remains the default.
    // The selected source opens on the PCM worker task, never blocking the main event loop.
    const bool use_azure = IsAzureTtsSelected();
    active_tts_is_azure_ = use_azure;
    PcmTtsPlayer::ChunkReader reader = [this, use_azure](std::vector<uint8_t>& chunk) {
        return use_azure ? azure_tts_source_.Read(chunk) : baidu_tts_source_.Read(chunk);
    };
    PcmTtsPlayer::PrepareCallback prepare = [this, text, use_azure]() {
        return use_azure ? azure_tts_source_.Open(text) : baidu_tts_source_.Open(text);
    };
    PcmTtsPlayer::CloseCallback close = [this, use_azure]() {
        if (use_azure) {
            azure_tts_source_.Close();
        } else {
            baidu_tts_source_.Close();
        }
    };
    const char* provider_name = use_azure ? "azure speech reminder" : "baidu reminder";
    if (!StartPcmTtsSession(provider_name, kBaiduTtsSampleRate, kBaiduTtsChannels,
                            std::move(reader), std::move(prepare), std::move(close))) {
        active_tts_is_azure_ = false;
        reminder_repeat_task_.reset();
        reminder_second_pass_ = false;
        reminder_manager_.MarkPlaybackFailed(id);
        reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        ESP_LOGW(TAG, "Failed to start reminder %lu playback", static_cast<unsigned long>(id));
        return false;
    }

    pcm_tts_reminder_id_ = id;
    Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str());
    return true;
}

void Application::HandlePcmTtsFinished(uint32_t session_id, PcmTtsPlayer::Error error) {
    // Worker-task context: hop to the main task before touching state, display or power save.
    Schedule([this, session_id, error]() {
        if (session_id != pcm_tts_session_id_) {
            ESP_LOGW(TAG, "Ignoring completion of stale PCM TTS session %lu",
                     static_cast<unsigned long>(session_id));
            return;
        }
        pcm_tts_session_id_ = 0;
        // The reminder this utterance speaks, 0 for the self test.
        const uint32_t reminder_id = pcm_tts_reminder_id_;
        pcm_tts_reminder_id_ = 0;
        active_tts_is_azure_ = false;
        const uint32_t dropped = pcm_tts_dropped_packets_.exchange(0);
        if (dropped > 0) {
            ESP_LOGW(TAG, "Dropped %lu server audio packets during PCM TTS playback",
                     static_cast<unsigned long>(dropped));
        }
        if (error == PcmTtsPlayer::Error::kSuccess) {
            ESP_LOGI(TAG, "PCM TTS session %lu finished", static_cast<unsigned long>(session_id));
        } else {
            // kCancelled is the normal outcome of a user interrupt, so it is not an error.
            ESP_LOGW(TAG, "PCM TTS session %lu finished with %s",
                     static_cast<unsigned long>(session_id), PcmTtsPlayer::GetErrorName(error));
        }
        bool waiting_for_second_pass = false;
        bool repeat_timer_failed = false;
        if (reminder_id != 0 && error == PcmTtsPlayer::Error::kSuccess &&
            !reminder_second_pass_ && reminder_repeat_task_) {
            const esp_err_t timer_err = esp_timer_start_once(reminder_repeat_timer_handle_, 2000000);
            if (timer_err == ESP_OK) {
                reminder_second_pass_ = true;
                waiting_for_second_pass = true;
                ESP_LOGI(TAG, "First reminder announcement finished; repeating in 2 seconds");
            } else {
                repeat_timer_failed = true;
                ESP_LOGE(TAG, "Could not schedule reminder repeat: %s", esp_err_to_name(timer_err));
            }
        }
        std::optional<ReminderTask> finished_reminder;
        const bool is_automatic_music_reminder = reminder_id != 0 && reminder_repeat_task_ &&
            (reminder_repeat_task_->action == ReminderAction::kPlayMusic ||
             reminder_repeat_task_->action == ReminderAction::kPlayTfMusic);
        const bool start_automatic_music_alarm = reminder_id != 0 &&
            error == PcmTtsPlayer::Error::kSuccess && !waiting_for_second_pass &&
            reminder_second_pass_ && is_automatic_music_reminder;
        const bool music_alarm_repeat_failed = repeat_timer_failed && is_automatic_music_reminder;
        if (start_automatic_music_alarm) {
            finished_reminder = *reminder_repeat_task_;
        }
        if (music_alarm_repeat_failed) {
            reminder_manager_.MarkPlaybackFailed(reminder_id);
            reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
        } else if (reminder_id != 0 && !waiting_for_second_pass && !start_automatic_music_alarm) {
            reminder_manager_.OnPlaybackFinished(reminder_id, error);
        }
        if (reminder_id != 0 && !waiting_for_second_pass) {
            reminder_repeat_task_.reset();
            reminder_second_pass_ = false;
            if (error != PcmTtsPlayer::Error::kSuccess) {
                reminder_retry_not_before_ms_ = NowMonotonicMs() + kReminderRetryDelayMs;
            }
        }
        Board::GetInstance().GetDisplay()->SetChatMessage("assistant", "");
        if (GetDeviceState() == kDeviceStateSpeaking) {
            SetDeviceState(kDeviceStateIdle);
        }
        if (start_automatic_music_alarm && finished_reminder) {
            // Scheduled music actions never wait for user confirmation. Network music uses its
            // PCM-start callback; TF-card music is handed directly to the independent DFPlayer.
            const bool started = finished_reminder->action == ReminderAction::kPlayTfMusic
                ? StartTfCardAlarm(*finished_reminder)
                : StartMusicAlarm(*finished_reminder);
            if (!started) {
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            }
            return;
        }
        if (music_alarm_repeat_failed) {
            ESP_LOGW(TAG, "Music alarm %lu will retry because its second announcement could not be scheduled",
                     static_cast<unsigned long>(reminder_id));
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            return;
        }
        if (reminder_id != 0 && error == PcmTtsPlayer::Error::kSuccess &&
            !waiting_for_second_pass) {
            // Ordinary reminders still wait for an explicit user response.
            StartReminderResponseListening();
            return;
        }
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    });
}

void Application::StartReminderResponseListening() {
    ReminderTask waiting;
    if (!reminder_manager_.GetAwaitingResponseTask(waiting)) {
        reminder_response_listening_ = false;
        reminder_response_resolution_pending_ = false;
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    reminder_response_deadline_ms_ = 0;
    reminder_response_resolution_pending_ = false;
#ifdef REMINDER_RESPONSE_DIAG
    reminder_response_vad_speaking_.store(false, std::memory_order_relaxed);
    reminder_audio_popped_ = reminder_audio_attempted_ = 0;
    reminder_audio_sent_ = reminder_audio_failed_ = reminder_audio_discarded_ = 0;
#endif
    if (protocol_ == nullptr) {
        ESP_LOGW(TAG, "Cannot listen for reminder %lu response: protocol unavailable",
                 static_cast<unsigned long>(waiting.id));
        reminder_manager_.DeferAwaitingResponse(waiting.id, kReminderRetryDelayMs);
        reminder_response_listening_ = false;
        reminder_response_resolution_pending_ = false;
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
        return;
    }

    reminder_response_listening_ = true;
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    if (!protocol_->IsAudioChannelOpened()) {
        if (!SetDeviceState(kDeviceStateConnecting)) {
            reminder_manager_.DeferAwaitingResponse(waiting.id, kReminderRetryDelayMs);
            reminder_response_listening_ = false;
            reminder_response_resolution_pending_ = false;
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
            return;
        }
        const auto mode = GetDefaultListeningMode();
        ESP_LOGI(TAG, "Reminder response listening mode: %s",
                 mode == kListeningModeManualStop ? "manual" : "auto");
        Schedule([this, mode]() { ContinueOpenAudioChannel(mode); });
        return;
    }

    ESP_LOGI(TAG, "Starting response listening for reminder %lu",
             static_cast<unsigned long>(waiting.id));
    const auto mode = GetDefaultListeningMode();
    ESP_LOGI(TAG, "Reminder response listening mode: %s",
             mode == kListeningModeManualStop ? "manual" : "auto");
    SetListeningMode(mode);
}

void Application::Schedule(std::function<void()>&& callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::GetDefaultListeningMode() const {
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    StopPcmTts("reboot");
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(const std::string& url, const std::string& version) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    std::string upgrade_url = url;
    std::string version_info = version.empty() ? "(Manual upgrade)" : version;

    if (GetDeviceState() == kDeviceStateNotifying) {
        StopNotification();
    }
    StopPcmTts("firmware upgrade");

    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());

    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download",
          Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);

    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = Ota::Upgrade(upgrade_url, [this, display](int progress, size_t speed) {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
        Schedule([display, message = std::string(buffer)]() {
            display->SetChatMessage("system", message.c_str());
        });
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG,
                 "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start();                              // Restart audio service
        board.SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);  // Restore power save level
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "cancel",
              Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000));  // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    auto state = GetDeviceState();

    if (state == kDeviceStateIdle) {
        // May be called from outside the main task (e.g. board button
        // callbacks), so schedule the invocation instead of running it here
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateIdle) {
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateNotifying) {
        Schedule([this, wake_word]() {
            if (GetDeviceState() == kDeviceStateNotifying) {
                StopNotification();
                BeginWakeWordInvoke(wake_word);
            }
        });
    } else if (state == kDeviceStateSpeaking) {
        Schedule([this]() {
            StopPcmTts("wake word invoke");
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (state == kDeviceStateListening) {
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::CanEnterSleepMode() {
    if (GetDeviceState() != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::RegisterMcpBroadcastCallback(std::function<void(const std::string&)> callback) {
    mcp_broadcast_callback_ = std::move(callback);
}

void Application::SendMcpMessage(const std::string& payload) {
    // Always schedule to run in main task for thread safety
    Schedule([this, payload]() {
        if (protocol_) {
            protocol_->SendMcpMessage(payload);
        }
        if (mcp_broadcast_callback_) {
            mcp_broadcast_callback_(payload);
        }
    });
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
            case kAecOff:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
                break;
            case kAecOnServerSide:
                audio_service_.EnableDeviceAec(false);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
            case kAecOnDeviceSide:
                audio_service_.EnableDeviceAec(true);
                display->ShowNotification(Lang::Strings::RTC_MODE_ON);
                break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}

void Application::PlaySound(const std::string_view& sound) { audio_service_.PlaySound(sound); }

void Application::ResetProtocol() {
    Schedule([this]() {
        if (GetDeviceState() == kDeviceStateNotifying) {
            StopNotification();
        }
        StopPcmTts("reset protocol");
        // Close audio channel if opened
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
        // Reset protocol
        protocol_.reset();
    });
}
