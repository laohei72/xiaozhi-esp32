#pragma once

#include <cstddef>
#include <string>

namespace MusicIndexManager {

bool Initialize();
bool BeginUpload();
bool AppendUploadChunk(const char* data, size_t length);
bool FinishUpload(size_t& imported_count, std::string& error);
void AbortUpload();

bool List(const std::string& query, int offset, int limit,
          std::string& result, std::string& error);

}  // namespace MusicIndexManager
