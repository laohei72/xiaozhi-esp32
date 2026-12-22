#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "dfplayer_track.h"

namespace MusicIndexManager {

bool Initialize();
bool BeginUpload();
bool AppendUploadChunk(const char* data, size_t length);
bool FinishUpload(size_t& imported_count, std::string& error);
void AbortUpload();

bool List(const std::string& query, int offset, int limit,
          std::string& result, std::string& error);
bool GetAllTracks(std::vector<DFPlayerTrackRef>& tracks, std::string& error);
bool GetTrackName(uint8_t folder, uint8_t track, std::string& name);

}  // namespace MusicIndexManager
