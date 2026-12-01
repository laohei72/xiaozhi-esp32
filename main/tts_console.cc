#include "tts_console.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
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

bool SaveBaiduValue(const char* key, const std::string& value) {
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

    std::printf("百度 TTS 配置状态：\r\n");
    std::printf("  AK：%s\r\n", has_ak ? "已配置" : "未配置");
    std::printf("  SK：%s\r\n", has_sk ? "已配置" : "未配置");
    if (has_voice) {
        std::printf("  Voice：%s\r\n", value.c_str());
    } else {
        std::printf("  Voice：5003（默认）\r\n");
    }
}

int SetBaiduValue(const char* key, const char* label) {
    std::string value;
    if (!ReadHiddenLine(label, value)) {
        return 1;
    }
    if (!SaveBaiduValue(key, value)) {
        std::printf("保存失败；未确认新配置有效。\r\n");
        return 1;
    }
    std::printf("保存成功，已从 NVS 回读验证。\r\n");
    return 0;
}

int TtsCommand(int argc, char** argv) {
    if (argc == 1 || (argc == 2 && std::strcmp(argv[1], "help") == 0)) {
        std::printf(
            "命令：\r\n"
            "  tts status             查看百度配置状态\r\n"
            "  tts baidu set-ak       设置百度 AK（输入不回显）\r\n"
            "  tts baidu set-sk       设置百度 SK（输入不回显）\r\n"
            "  tts baidu set-voice    设置百度音色 ID\r\n"
            "  tts baidu test         播放百度 TTS 测试语句\r\n");
        return 0;
    }

    if (argc == 2 && std::strcmp(argv[1], "status") == 0) {
        PrintStatus();
        return 0;
    }

    if (argc == 3 && std::strcmp(argv[1], "baidu") == 0) {
        if (std::strcmp(argv[2], "set-ak") == 0) {
            return SetBaiduValue("tts_api_key", "请输入百度 AK");
        }
        if (std::strcmp(argv[2], "set-sk") == 0) {
            return SetBaiduValue("tts_secret_key", "请输入百度 SK");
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
            if (!SaveBaiduValue("tts_voice", voice)) {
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
            g_application->StartPcmTtsTest();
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

    const esp_console_cmd_t command = {
        .command = "tts",
        .help = "Baidu TTS configuration and playback test",
        .hint = nullptr,
        .func = &TtsCommand,
        .argtable = nullptr,
    };
    err = esp_console_cmd_register(&command);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "Failed to register tts command: %s", esp_err_to_name(err));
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
