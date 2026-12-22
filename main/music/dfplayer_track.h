#pragma once

#include <cstdint>

// A TF-card track is identified by both its numbered folder and track number.
// Folder 1-99 and track 1-255 match the imported song-index format.
struct DFPlayerTrackRef {
    uint8_t folder = 0;
    uint8_t track = 0;
};
