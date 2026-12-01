#include "azure_tts_source.h"

#include <algorithm>
#include <utility>

#include <esp_log.h>

#include "http.h"

namespace {

constexpr char kTag[] = "AzureTts";
constexpr char kDefaultVoice[] = "zh-CN-XiaoxiaoNeural";
constexpr int kRequestTimeoutMs = 8000;
constexpr int kBodyReadTimeoutMs = 1000;
constexpr size_t kReadChunkBytes = 4096;
constexpr size_t kMaxErrorBodyBytes = 512;
constexpr char kOutputFormat[] = "raw-24khz-16bit-mono-pcm";

std::string EscapeXml(const std::string& text) {
    std::string escaped;
    escaped.reserve(text.size());
    for (char ch : text) {
        switch (ch) {
            case '&': escaped += "&amp;"; break;
            case '<': escaped += "&lt;"; break;
            case '>': escaped += "&gt;"; break;
            case '"': escaped += "&quot;"; break;
            case '\'': escaped += "&apos;"; break;
            default: escaped.push_back(ch); break;
        }
    }
    return escaped;
}

std::string BuildSsml(const std::string& text, const std::string& voice) {
    return "<speak version=\"1.0\" xml:lang=\"zh-CN\"><voice name=\"" +
           EscapeXml(voice) + "\">" + EscapeXml(text) + "</voice></speak>";
}

std::string ReadErrorBody(Http& http) {
    std::string body;
    char buffer[128];
    while (body.size() < kMaxErrorBodyBytes) {
        auto read = http.Read(buffer, std::min(sizeof(buffer), kMaxErrorBodyBytes - body.size()));
        if (!read || read.value() <= 0) {
            break;
        }
        body.append(buffer, static_cast<size_t>(read.value()));
    }
    return body;
}

}  // namespace

AzureTtsSource::AzureTtsSource(ConfigLoader config_loader, HttpFactory http_factory)
    : config_loader_(std::move(config_loader)), http_factory_(std::move(http_factory)) {}

AzureTtsSource::~AzureTtsSource() { CloseTransport(); }

PcmTtsPlayer::Error AzureTtsSource::Open(const std::string& text) {
    CloseTransport();
    if (text.empty()) {
        ESP_LOGE(kTag, "Refusing an Azure TTS request with empty text");
        return PcmTtsPlayer::Error::kAudioFormatError;
    }
    session_generation_ = cancel_generation_.load(std::memory_order_acquire);

    AzureTtsConfig config;
    if (!config_loader_ || !config_loader_(config) || config.key.empty() ||
        config.region.empty()) {
        ESP_LOGW(kTag, "Azure Speech is not configured (azure_speech_key / azure_speech_region)");
        return PcmTtsPlayer::Error::kApiKeyMissing;
    }
    if (config.voice.empty()) {
        config.voice = kDefaultVoice;
    }

    std::unique_ptr<Http> http = http_factory_ ? http_factory_() : nullptr;
    if (!http) {
        ESP_LOGE(kTag, "No network transport for the Azure Speech request");
        return PcmTtsPlayer::Error::kHttpFailed;
    }

    std::string body = BuildSsml(text, config.voice);
    const std::string url = "https://" + config.region +
                            ".tts.speech.microsoft.com/cognitiveservices/v1";
    http->SetTimeout(kRequestTimeoutMs);
    http->SetKeepAlive(false);
    http->SetHeader("Ocp-Apim-Subscription-Key", config.key);
    http->SetHeader("Content-Type", "application/ssml+xml");
    http->SetHeader("X-Microsoft-OutputFormat", kOutputFormat);
    http->SetHeader("User-Agent", "xiaozhi-esp32");
    http->SetContent(std::move(body));

    auto opened = http->Open("POST", url);
    if (!opened) {
        if (!IsCancelRequested()) {
            ESP_LOGW(kTag, "Azure Speech request failed to open");
        }
        http->Close();
        return IsCancelRequested() ? PcmTtsPlayer::Error::kCancelled
                                   : PcmTtsPlayer::Error::kHttpFailed;
    }

    auto status = http->GetStatusCode();
    if (!status) {
        if (!IsCancelRequested()) {
            ESP_LOGW(kTag, "Azure Speech status request failed");
        }
        http->Close();
        return IsCancelRequested() ? PcmTtsPlayer::Error::kCancelled
                                   : PcmTtsPlayer::Error::kHttpFailed;
    }

    if (status.value() != 200) {
        const std::string error_body = ReadErrorBody(*http);
        http->Close();
        if (!IsCancelRequested()) {
            ESP_LOGW(kTag, "Azure Speech rejected request: HTTP %d, response: %s",
                     status.value(), error_body.empty() ? "(empty)" : error_body.c_str());
        }
        return IsCancelRequested() ? PcmTtsPlayer::Error::kCancelled
                                   : PcmTtsPlayer::Error::kServiceRejected;
    }

    if (IsCancelRequested()) {
        http->Close();
        return PcmTtsPlayer::Error::kCancelled;
    }

    // The requested raw format is exactly the PCM format accepted by AudioService.
    http->SetTimeout(kBodyReadTimeoutMs);
    http_ = std::move(http);
    ESP_LOGI(kTag, "Streaming Azure Speech audio: %d Hz / %d channel", kSampleRate, kChannels);
    return PcmTtsPlayer::Error::kSuccess;
}

PcmTtsPlayer::ReadResult AzureTtsSource::Read(std::vector<uint8_t>& chunk) {
    if (!http_) {
        chunk.clear();
        return PcmTtsPlayer::ReadResult::kEndOfStream;
    }
    chunk.resize(kReadChunkBytes);
    auto read = http_->Read(reinterpret_cast<char*>(chunk.data()), chunk.size());
    if (!read) {
        if (!IsCancelRequested()) {
            ESP_LOGW(kTag, "Azure Speech PCM stream read failed");
        }
        chunk.clear();
        CloseTransport();
        return PcmTtsPlayer::ReadResult::kHttpFailed;
    }
    if (read.value() <= 0) {
        chunk.clear();
        CloseTransport();
        return PcmTtsPlayer::ReadResult::kEndOfStream;
    }
    chunk.resize(static_cast<size_t>(read.value()));
    return PcmTtsPlayer::ReadResult::kOk;
}

void AzureTtsSource::Close() { CloseTransport(); }

void AzureTtsSource::Cancel() {
    cancel_generation_.fetch_add(1, std::memory_order_acq_rel);
}

bool AzureTtsSource::IsCancelRequested() const {
    return cancel_generation_.load(std::memory_order_acquire) != session_generation_;
}

void AzureTtsSource::CloseTransport() {
    if (http_) {
        http_->Close();
        http_.reset();
    }
}
