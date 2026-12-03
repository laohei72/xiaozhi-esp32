#include "tts_console.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <unistd.h>

#include "application.h"
#include "esp_console.h"
#include "esp_err.h"
#include "esp_log.h"
#include "nvs.h"

namespace {

constexpr char kTag[] = "TtsConsole";
constexpr char kNvsNamespace[] = "reminder";
constexpr size_t kMaxCredentialLength = 256;
constexpr char kDefaultAzureVoice[] = "zh-CN-XiaoxiaoNeural";

Application* g_application = nullptr;
esp_console_repl_t* g_repl = nullptr;

bool ReadNvsString(const char* key, std::string& value) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        value.clear();
        return false;
    }

    size_t length = 0;
    err = nvs_get_str(handle, key, nullptr, &length);
    if (err != ESP_OK || length == 0) {
        nvs_close(handle);
        value.clear();
        return false;
    }

    value.resize(length);
    err = nvs_get_str(handle, key, value.data(), &length);
    nvs_close(handle);
    if (err != ESP_OK) {
        value.clear();
        return false;
    }
    while (!value.empty() && value.back() == '\0') {
        value.pop_back();
    }
    return true;
}

bool WriteNvsString(const char* key, const std::string* value) {
    nvs_handle_t handle = 0;
    esp_err_t err = nvs_open(kNvsNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Cannot open reminder NVS namespace: %s", esp_err_to_name(err));
        return false;
    }

    if (value != nullptr) {
        err = nvs_set_str(handle, key, value->c_str());
    } else {
        err = nvs_erase_key(handle, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(kTag, "NVS update failed for %s: %s", key, esp_err_to_name(err));
        return false;
    }
    return true;
}

bool SaveConfigValue(const char* key, const std::string& value) {
    std::string previous;
    const bool had_previous = ReadNvsString(key, previous);

    if (!WriteNvsString(key, &value)) {
        // A failed commit should leave the old NVS value intact. Restore it explicitly as an
        // additional safeguard; the credential itself is never written to logs.
        WriteNvsString(key, had_previous ? &previous : nullptr);
        return false;
    }

    std::string verified;
    if (ReadNvsString(key, verified) && verified == value) {
        return true;
    }

    ESP_LOGE(kTag, "NVS read-back verification failed for %s; restoring previous value", key);
    const bool restored = WriteNvsString(key, had_previous ? &previous : nullptr);
    if (!restored) {
        ESP_LOGE(kTag, "Could not restore the previous NVS value for %s", key);
    }
    return false;
}

// Reads one line directly from the active console stream after the REPL has dispatched the
// command. No line-editing echo or command history is used for credential input.
bool ReadHiddenLine(const char* label, std::string& value) {
    char buffer[kMaxCredentialLength + 1] = {};
    size_t length = 0;
    bool overflow = false;

    std::printf("%s（输入不回显，按 Enter 提交，Ctrl+C 取消）：", label);
    std::fflush(stdout);

    while (true) {
        unsigned char input = 0;
        const ssize_t count = ::read(STDIN_FILENO, &input, 1);
        if (count != 1) {
            std::printf("\r\n输入中断。\r\n");
            return false;
        }
        const int ch = input;
        if (ch == 3) {
            std::printf("\r\n已取消。\r\n");
            return false;
        }
        if (ch == '\r' || ch == '\n') {
            break;
        }
        if (ch == '\b' || ch == 127) {
            if (length > 0) {
                --length;
            }
            continue;
        }
        if (ch < 0x20) {
            continue;
        }
        if (length < kMaxCredentialLength) {
            buffer[length++] = static_cast<char>(ch);
        } else {
            overflow = true;
        }
    }

    std::printf("\r\n");
    if (overflow) {
        std::printf("输入过长，未保存（最多 %u 字节）。\r\n",
                    static_cast<unsigned>(kMaxCredentialLength));
        return false;
    }

    value.assign(buffer, length);
    const size_t first = value.find_first_not_of(" \t");
    if (first == std::string::npos) {
        value.clear();
        std::printf("输入不能为空。\r\n");
        return false;
    }
    const size_t last = value.find_last_not_of(" \t");
    value = value.substr(first, last - first + 1);
    return true;
}

void PrintStatus() {
    std::string value;
    const bool has_ak = ReadNvsString("tts_api_key", value) && !value.empty();
    const bool has_sk = ReadNvsString("tts_secret_key", value) && !value.empty();
    const bool has_voice = ReadNvsString("tts_voice", value) && !value.empty();
    std::string provider;
    const bool has_provider = ReadNvsString("tts_provider", provider) && !provider.empty();

    std::printf("当前提醒 TTS 提供商：%s\r\n",
                has_provider && provider == "azure" ? "微软 Azure Speech" : "百度（默认）");
    std::printf("百度 TTS 配置状态：\r\n");
    std::printf("  AK：%s\r\n", has_ak ? "已配置" : "未配置");
    std::printf("  SK：%s\r\n", has_sk ? "已配置" : "未配置");
    if (has_voice) {
        std::printf("  Voice：%s\r\n", value.c_str());
    } else {
        std::printf("  Voice：5003（默认）\r\n");
    }
    const bool has_azure_key =
        ReadNvsString("azure_speech_key", value) && !value.empty();
    std::string azure_region;
    const bool has_azure_region =
        ReadNvsString("azure_speech_region", azure_region) && !azure_region.empty();
    std::string azure_voice;
    const bool has_azure_voice =
        ReadNvsString("azure_speech_voice", azure_voice) && !azure_voice.empty();
    std::printf("微软 Azure Speech 配置状态：\r\n");
    std::printf("  Key：%s\r\n", has_azure_key ? "已配置" : "未配置");
    std::printf("  Region：%s\r\n",
                has_azure_region ? azure_region.c_str() : "未配置");
    std::printf("  Voice：%s%s\r\n",
                has_azure_voice ? azure_voice.c_str() : kDefaultAzureVoice,
                has_azure_voice ? "" : "（默认）");
}

int SetConfigValue(const char* key, const char* label) {
    std::string value;
    if (!ReadHiddenLine(label, value)) {
        return 1;
    }
    if (!SaveConfigValue(key, value)) {
        std::printf("保存失败；未确认新配置有效。\r\n");
        return 1;
    }
    std::printf("保存成功，已从 NVS 回读验证。\r\n");
    return 0;
}


int MusicCommand(int argc, char** argv) {
    if (argc == 1 || (argc == 2 && std::strcmp(argv[1], "help") == 0)) {
        std::printf(
            "音乐测试命令（服务器：192.168.3.180:8765）：\\r\\n"
            "  music list       从电脑读取歌曲列表\\r\\n"
            "  music play N     播放列表中的第 N 首歌曲\\r\\n"
            "  music pause      暂停并保存已确认的播放位置\\r\\n"
            "  music resume     从保存的位置继续播放\\r\\n"
            "  music stop       停止播放\\r\\n"
            "  music status     查看播放状态和续播位置\\r\\n"
            "提示：先执行 music list；播放期间唤醒词检测关闭，暂停/停止后恢复。\\r\\n");
        return 0;
    }
    if (g_application == nullptr) {
        std::printf("应用尚未初始化，无法执行音乐测试。\\r\\n");
        return 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "list") == 0) {
        g_application->MusicFetchTest();
        return 0;
    }
    if (argc == 3 && std::strcmp(argv[1], "play") == 0) {
        char* end = nullptr;
        const unsigned long index = std::strtoul(argv[2], &end, 10);
        if (argv[2][0] == '\\0' || end == nullptr || *end != '\\0' || index == 0 ||
            index > 64) {
            std::printf("歌曲序号必须是 1 到 64 的整数。\\r\\n");
            return 1;
        }
        g_application->MusicPlayTest(static_cast<size_t>(index));
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "pause") == 0) {
        g_application->MusicPauseTest();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "resume") == 0) {
        g_application->MusicResumeTest();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "stop") == 0) {
        g_application->MusicStopTest();
        return 0;
    }
    if (argc == 2 && std::strcmp(argv[1], "status") == 0) {
        g_application->MusicStatusTest();
        return 0;
    }
    std::printf("参数不正确。输入 music help 查看命令。\\r\\n");
    return 1;
}

int TtsCommand(int argc, char** argv) {
    if (argc == 1 || (argc == 2 && std::strcmp(argv[1], "help") == 0)) {
        std::printf(
            "命令：\r\n"
            "  tts status                查看提供商选择及百度/Azure 配置状态\r\n"
            "  tts provider baidu        提醒播报使用百度 TTS（默认）\r\n"
            "  tts provider azure        提醒播报使用微软 Azure Speech\r\n"
            "  tts baidu set-ak          设置百度 AK（输入不回显）\r\n"
            "  tts baidu set-sk          设置百度 SK（输入不回显）\r\n"
            "  tts baidu set-voice       设置百度音色 ID\r\n"
            "  tts baidu test            播放百度 TTS 测试语句\r\n"
            "  tts azure set-key         设置 Azure Speech Key（输入不回显）\r\n"
            "  tts azure set-region      设置 Azure Speech Region\r\n"
            "  tts azure set-voice       设置 Azure Speech Voice\r\n"
            "  tts azure test            播放 Azure Speech 测试语句\r\n");
        return 0;
    }

    if (argc == 2 && std::strcmp(argv[1], "status") == 0) {
        PrintStatus();
        return 0;
    }

    if (argc == 3 && std::strcmp(argv[1], "provider") == 0) {
        if (std::strcmp(argv[2], "baidu") != 0 && std::strcmp(argv[2], "azure") != 0) {
            std::printf("提供商只能是 baidu 或 azure。\r\n");
            return 1;
        }
        if (!SaveConfigValue("tts_provider", argv[2])) {
            std::printf("保存提供商选择失败。\r\n");
            return 1;
        }
        std::printf("提醒 TTS 提供商已设置为：%s。\r\n",
                    std::strcmp(argv[2], "azure") == 0 ? "微软 Azure Speech" : "百度");
        return 0;
    }

    if (argc == 3 && std::strcmp(argv[1], "azure") == 0) {
        if (std::strcmp(argv[2], "test") == 0) {
            if (g_application == nullptr) {
                std::printf("应用尚未初始化，无法启动测试。\r\n");
                return 1;
            }
            g_application->StartPcmTtsTest(true);
            std::printf("已请求启动 Azure Speech TTS 测试；请查看后续设备日志和播报结果。\r\n");
            return 0;
        }
        if (std::strcmp(argv[2], "set-key") == 0) {
            return SetConfigValue("azure_speech_key", "请输入 Azure Speech Key");
        }
        if (std::strcmp(argv[2], "set-region") == 0 ||
            std::strcmp(argv[2], "set-voice") == 0) {
            const bool is_region = std::strcmp(argv[2], "set-region") == 0;
            std::string value;
            if (!ReadHiddenLine(is_region ? "请输入 Azure Speech Region"
                                          : "请输入 Azure Speech Voice",
                                value)) {
                return 1;
            }
            const size_t max_length = is_region ? 64 : 128;
            const bool valid = !value.empty() && value.size() <= max_length &&
                std::all_of(value.begin(), value.end(), [](unsigned char ch) {
                    return std::isalnum(ch) != 0 || ch == '-';
                });
            if (!valid) {
                std::printf("格式不正确（仅允许字母、数字和连字符），未保存。\r\n");
                return 1;
            }
            const char* key = is_region ? "azure_speech_region" : "azure_speech_voice";
            if (!SaveConfigValue(key, value)) {
                std::printf("保存失败；未确认新配置有效。\r\n");
                return 1;
            }
            std::printf("保存成功，已从 NVS 回读验证。\r\n");
            return 0;
        }
    }

    if (argc == 3 && std::strcmp(argv[1], "baidu") == 0) {
        if (std::strcmp(argv[2], "set-ak") == 0) {
            return SetConfigValue("tts_api_key", "请输入百度 AK");
        }
        if (std::strcmp(argv[2], "set-sk") == 0) {
            return SetConfigValue("tts_secret_key", "请输入百度 SK");
        }
        if (std::strcmp(argv[2], "set-voice") == 0) {
            std::string voice;
            if (!ReadHiddenLine("请输入百度音色 ID（默认 5003）", voice)) {
                return 1;
            }
            if (voice.size() > 16 ||
                !std::all_of(voice.begin(), voice.end(), [](unsigned char ch) {
                    return std::isdigit(ch) != 0;
                })) {
                std::printf("音色 ID 只能由 1 到 16 位数字组成，未保存。\r\n");
                return 1;
            }
            if (!SaveConfigValue("tts_voice", voice)) {
                std::printf("保存失败；未确认新配置有效。\r\n");
                return 1;
            }
            std::printf("音色已保存并回读验证。\r\n");
            return 0;
        }
        if (std::strcmp(argv[2], "test") == 0) {
            if (g_application == nullptr) {
                std::printf("应用尚未初始化，无法启动测试。\r\n");
                return 1;
            }
            g_application->StartPcmTtsTest(false);
            std::printf("已请求启动百度 TTS 测试；请查看后续设备日志和播报结果。\r\n");
            return 0;
        }
    }

    std::printf("参数不正确。输入 tts help 查看命令。\r\n");
    return 1;
}

}  // namespace

bool InitializeTtsConsole(Application& application) {
    if (g_repl != nullptr) {
        return true;
    }
    g_application = &application;

    // Use the stdio backend already configured by ESP-IDF (UART0 at 115200 on this board).
    // Do not install or reconfigure a second UART driver.
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "xiaozhi>";
    repl_config.max_cmdline_length = 128;
    repl_config.max_cmdline_args = 8;

    esp_err_t err = esp_console_new_repl_stdio(&repl_config, &g_repl);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to create stdio console REPL: %s", esp_err_to_name(err));
        g_repl = nullptr;
        return false;
    }

    esp_console_cmd_t command = {};
    command.command = "tts";
    command.help = "Baidu and Azure TTS configuration and provider selection";
    command.func = &TtsCommand;
    err = esp_console_cmd_register(&command);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register tts command: %s", esp_err_to_name(err));
        g_repl->del(g_repl);
        g_repl = nullptr;
        return false;
    }

    esp_console_cmd_t music_command = {};
    music_command.command = "music";
    music_command.help = "Music library and PCM playback test";
    music_command.func = &MusicCommand;
    err = esp_console_cmd_register(&music_command);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register music command: %s", esp_err_to_name(err));
        g_repl->del(g_repl);
        g_repl = nullptr;
        return false;
    }

    err = esp_console_start_repl(g_repl);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to start console REPL: %s", esp_err_to_name(err));
        g_repl->del(g_repl);
        g_repl = nullptr;
        return false;
    }

    ESP_LOGI(kTag, "TTS console ready on the active stdio console");
    return true;
}
