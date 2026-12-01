#ifndef AZURE_TTS_SOURCE_H_
#define AZURE_TTS_SOURCE_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "pcm_tts_player.h"

class Http;

struct AzureTtsConfig {
    std::string key;
    std::string region;
    std::string voice{"zh-CN-XiaoxiaoNeural"};
};

// Azure Speech REST source. Requests raw 24 kHz mono s16le PCM so its body can be streamed
// directly into the existing PcmTtsPlayer / AudioService path without WAV decoding.
class AzureTtsSource {
public:
    using ConfigLoader = std::function<bool(AzureTtsConfig& config)>;
    using HttpFactory = std::function<std::unique_ptr<Http>()>;

    static constexpr int kSampleRate = 24000;
    static constexpr int kChannels = 1;

    AzureTtsSource(ConfigLoader config_loader, HttpFactory http_factory);
    ~AzureTtsSource();

    AzureTtsSource(const AzureTtsSource&) = delete;
    AzureTtsSource& operator=(const AzureTtsSource&) = delete;

    PcmTtsPlayer::Error Open(const std::string& text);
    PcmTtsPlayer::ReadResult Read(std::vector<uint8_t>& chunk);
    void Close();
    void Cancel();

private:
    void CloseTransport();
    bool IsCancelRequested() const;

    ConfigLoader config_loader_;
    HttpFactory http_factory_;
    std::unique_ptr<Http> http_;
    std::atomic<uint32_t> cancel_generation_{0};
    uint32_t session_generation_ = 0;
};

#endif  // AZURE_TTS_SOURCE_H_
