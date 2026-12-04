#ifndef REMINDER_STORAGE_H_
#define REMINDER_STORAGE_H_

#include <string>

namespace ReminderStorage {

// Mounts the dedicated "reminders" LittleFS partition. A blank, newly provisioned
// partition may be formatted; a non-blank mount failure is never auto-formatted.
bool Initialize();
bool IsReady();

// Returns true when the file was read. |not_found| distinguishes a missing file
// from an I/O error. The caller validates the JSON payload.
bool Read(std::string& data, bool& not_found);

// Atomically writes the reminder tasks file without touching music history.
bool WriteAtomically(const std::string& data);

// Reads a separate application data file from the already-mounted reminders partition.
// Only the dedicated music history filename is accepted by these generic helpers.
bool ReadMusicHistory(std::string& data, bool& not_found);

// Atomically writes the separate music history file without touching tasks.json.
bool WriteMusicHistoryAtomically(const std::string& data);

}  // namespace ReminderStorage

#endif  // REMINDER_STORAGE_H_
