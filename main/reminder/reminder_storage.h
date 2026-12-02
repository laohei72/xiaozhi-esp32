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

// Replaces the primary file through a temporary file, read-back verification,
// and LittleFS rename. A failed write leaves the previous primary file intact.
bool WriteAtomically(const std::string& data);

}  // namespace ReminderStorage

#endif  // REMINDER_STORAGE_H_
