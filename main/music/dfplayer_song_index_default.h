#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace dfplayer_song_index {
inline constexpr std::array<const char*, 0> kTitles{};
inline const char* Get(uint16_t track) {
    return track > 0 && static_cast<size_t>(track) <= kTitles.size()
        ? kTitles[track - 1]
        : nullptr;
}
}  // namespace dfplayer_song_index
