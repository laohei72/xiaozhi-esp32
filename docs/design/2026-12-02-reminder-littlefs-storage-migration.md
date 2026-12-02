# Reminder storage migration: NVS to LittleFS

Date: 2026-12-02
Status: approved direction; implementation in progress
Target branch: `feature/reminder-littlefs-storage`
Base branch: `feature/water-purifier-voice-control`

## Decision

Move reminder-task persistence out of NVS and into a dedicated LittleFS data partition.

- LittleFS owns the reminder JSON file and its runtime updates.
- NVS remains responsible for Wi-Fi, device settings, Baidu/Azure TTS credentials, and other small configuration values.
- Keep the existing reminder MCP tools, task state machine, task limits, and JSON task schema unless a compatibility issue is demonstrated.
- Do not erase, resize, relocate, or reinitialize the existing NVS partition as part of this migration.
- Do not flash or modify the physical device until the partition layout, migration path, build, and recovery behavior have been verified.

## Findings from the current branch

- `ReminderManager` currently stores the whole task collection as JSON in NVS namespace `reminder_tasks`, key `tasks_v1`.
- The serialized root has `version: 1` and a `tasks` array. The existing per-task fields are written by `BuildTasksJson()`.
- `LoadLocked()` reads that NVS key and parses the JSON; `SaveLocked()` serializes the whole collection and writes it through `Settings::SetString()`.
- On NVS write failure, `PruneAndSave()` removes the oldest completed/cancelled history item and retries. This is the behavior to retire once LittleFS is active.
- The current 16 MB table is `partitions/v2/16m.csv`: NVS at `0x9000` size `0x4000`; OTA app slots occupy through `0x800000`; the `assets` SPIFFS partition begins at `0x800000` and is declared as 8 MB.
- The current 8 MB table has a different layout and must not be changed as a side effect of this board-specific migration.
- `Assets` looks up the partition named `assets` and reads its packed memory-mapped asset format. That partition cannot simply be mounted as LittleFS.

## Partition-layout constraint

A separate LittleFS partition is required. The existing 16 MB layout has no unallocated flash region after the 8 MB assets partition, so LittleFS cannot be added by merely appending a CSV row.

A first candidate has been added to the 16 MB table on the work branch:
- Keep the two OTA app slots unchanged; they still end at `0x800000`.
- Keep `assets` at `0x800000`, reduce it from 8 MB to 7 MB.
- Add `reminders`, type `data`, subtype `littlefs`, at `0xF00000`, size 1 MB.
- Keep NVS at `0x9000`, size `0x4000`; do not change the 8 MB table.

The 1 MB LittleFS allocation is intentionally generous for the current 16-active-task limit, the existing 64-entry restore bound, JSON history, and temporary replacement file. The build system obtains the `assets` partition size and passes it as `--max_size` to the asset generator, so the Bread Compact build will reject an asset image that exceeds the proposed 7 MB limit. This candidate is not considered release-verified until that build succeeds and the generated asset image size is inspected.

The `joltwallet/littlefs` managed component is pinned on the work branch to a stable version. The application mounts the partition at runtime; it does not need to generate a pre-populated LittleFS image. The component documentation notes that LittleFS image generation is not supported on Windows, which is not required for this runtime-created reminder store.

Keep the following checks before device flashing:
1. Confirm the generated assets image fits in 7 MB with margin.
2. Confirm all offsets, alignment, OTA slot sizes, assets bounds, and total 16 MB flash bounds.
3. Confirm the 1 MB partition is blank or erase only this newly allocated partition during first provisioning; never format a non-blank mount failure automatically.
4. Preserve the existing assets label and packed-asset behavior.

The candidate layout is committed to the work branch for build validation; it is not yet flashed to the device.

## Migration and persistence requirements

1. Mount LittleFS before `ReminderManager::Init()` loads reminder data.
2. Use a single versioned JSON file. Initially retain the existing version-1 JSON shape and task fields so the business/data model does not change.
3. On first migration, if the LittleFS file does not exist, read the legacy NVS `reminder_tasks/tasks_v1` value.
4. Validate the legacy JSON before copying it. Write to a temporary file, flush/close it, reopen and validate it, then atomically promote it to the primary file.
5. Do not remove or overwrite the legacy NVS reminder value until the LittleFS copy has been reopened and validated. Preserve it if mount, write, read-back, or validation fails.
6. After a successful migration, stop writing reminder tasks to NVS. Remove the legacy reminder key only after the new file is confirmed durable; this releases NVS capacity while leaving unrelated NVS namespaces and keys untouched.
7. For normal updates, use a temporary-file + validated replacement strategy. A failed write must leave the last known-good reminder file intact.
8. Bound file size and task count; handle malformed JSON, truncated files, full filesystem, mount failure, and interrupted updates without silently replacing valid data with an empty task list.
9. If LittleFS is unavailable, do not erase NVS or silently claim a reminder mutation was saved. Keep existing data recoverable and report storage-unavailable errors for operations that require persistence.
10. Keep reminder playback, response handling, recurring scheduling, and MCP tool semantics unchanged.

## Recovery and compatibility

- The migration must be idempotent: rebooting after any migration step must either load the validated LittleFS file or safely retry from the still-preserved NVS source.
- Never migrate an invalid/empty fallback value over a valid LittleFS file.
- Do not automatically format LittleFS on mount failure. Formatting would destroy recoverable reminder data.
- Keep a clear backup/recovery path during development and test old-firmware rollback behavior. Once the legacy NVS key is removed, an older firmware that only reads NVS will not see the migrated tasks; this limitation must be documented before release.
- The TTS credentials and Wi-Fi settings in NVS must remain intact.

## Verification before device flashing

- Build the Bread Compact Wi-Fi target with the existing wake word and board settings.
- Verify partition-table geometry and generated asset image fit.
- Test first boot with legacy NVS data, first boot with no legacy data, reboot after successful migration, and repeated migration attempts.
- Inject LittleFS mount failure, full-volume/write failure, malformed/truncated JSON, and interruption between temporary write and promotion.
- Verify a failed save preserves the previous file and does not lose active reminders.
- Verify create/update/cancel/respond/recurring reminders and restart recovery.
- Verify TTS credentials, Wi-Fi configuration, and normal AI conversation remain unaffected.
- Only after these checks should a test build be flashed to the device.

## Scope boundary

This change is limited to reminder persistence and the partition space needed for its dedicated filesystem. It must not alter TTS backends, serial TTS configuration, water-purifier integration, audio playback, wake-word configuration, or the existing NVS configuration storage.
