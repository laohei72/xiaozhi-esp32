# Music playlist and repeat playback design

Date: 2026-12-04
Branch: feature/music-playback

## Goal

Add a bounded playback-plan layer above the existing single-track MusicPlayer. Keep MusicPlayer responsible only for one PCM/HTTP session and keep Application as the sole owner of audio arbitration.

## User-visible capabilities

- Play one local-library song a finite number of times (1-99).
- Play an ordered list of 1-20 local-library songs for a finite number of complete rounds (1-99).
- Repeat one song or a complete list indefinitely when the user explicitly requests looping.
- Preserve the plan across pause/resume and automatic interruption/resume.
- A new explicit play plan replaces the previous plan.
- Stop cancels both the active track and the entire plan.

A list round is sequential: A, B, C, A, B, C. It is not A, A, B, B, C, C.

## MCP contract

Extend self.music.control without adding a separate queue:
- action: play | pause | resume | stop
- song_id: existing single-song compatibility input
- song_ids: optional comma-separated exact IDs returned by self.music.list; max 20 IDs
- repeat_count: optional integer 1-99, default 1
- loop: optional boolean, default false

Validation:
- For play, require either song_id or song_ids, never both.
- Resolve every ID against the currently loaded local library before accepting the plan.
- Reject empty IDs, duplicates, unknown IDs, more than 20 songs, repeat_count outside 1-99, and loop=true combined with a non-default finite repeat count.
- Never accept titles or guessed IDs as substitutes for exact library IDs.
- The model must call self.music.list first for named-song requests.

## Playback-plan state

Application owns a plan consisting of:
- ordered vector of validated MusicPlayer::Track entries
- current track index
- completed-round count / finite rounds remaining
- infinite-loop flag
- active flag

The current MusicPlayer remains a one-track worker. When a track reports kCompleted, Application advances the plan and starts the next track only after the previous session has ended and the output has drained.

## Result semantics

- kCompleted: advance to the next track; after the last track, either finish the plan, begin another round, or wrap indefinitely.
- kPaused: do not advance or decrement a round. Resume the same MusicPlayer track at its confirmed HTTP Range offset.
- kStopped: clear the complete plan and do not auto-resume.
- HTTP, invalid-response, or audio errors: terminate the plan, log the failure, and do not retry indefinitely.
- A pause/resume session is one logical track play. Only a completed full track advances the plan.
- The finite repeat count counts complete list rounds. A single-song plan is the one-item special case.

## Audio arbitration

- Reminder insertion pauses the current track and leaves the plan untouched. After the reminder response conversation fully returns to Idle, resume the same track and offset.
- Wake-word interruption and AI conversation pause the current track and leave the plan untouched. Resume only under the existing verified Application arbitration rules.
- A due reminder keeps priority over the next track. If a track completes at the same time a reminder becomes due, defer the next track until the reminder lifecycle is complete.
- User pause preserves the plan but clears automatic-resume intent; explicit resume continues it.
- User stop clears the plan, current/pending track, and automatic-resume intent.
- A new play plan replaces the old plan, including a paused plan.

## Pending-start behavior

The existing single pending-play slot remains a start trigger, not a multi-song queue. The playback plan itself owns the sequence. While the device is not Idle, only the current plan's next track may be pending. New plans replace the entire old plan. No unbounded queue is introduced.

## Persistence

Do not persist an active playback plan across device reboot in this phase. A reboot starts with no music session or loop. This avoids unexpectedly starting music after power restoration. Reminder persistence remains entirely separate.

## Implementation and verification order

1. Add plan state and a single completion handler shared by initial Play and Resume callbacks.
2. Implement finite single-song repeat and verify pause/resume.
3. Extend the same plan to ordered multi-song rounds.
4. Add explicit infinite single-song/list loop mode.
5. Update MCP descriptions and status reporting so the model cannot claim unsupported behavior.
6. Compile with the user's ESP-IDF 6.1.1 environment, then test on ESP32-S3:
   - one song x3
   - three songs x2 in full-list order
   - single and list infinite loop, then stop
   - pause/resume during a track
   - wake-word interruption during a track
   - reminder interruption during a track and between tracks
   - new plan replacing a paused/active plan
   - playback error terminates cleanly
7. Only after repeat/playlist passes, implement playback history as a separate LittleFS file and MCP query tool.

## Explicit non-goals

- No next/skip command.
- No external music search or internet streaming.
- No direct MP3 decoding on ESP32.
- No unbounded playlist queue.
- No automatic restoration of playback after reboot.
- No changes to the existing PCM format, HTTP Range protocol, or reminder state machine.


## Implementation status (2026-12-04)

Runtime implementation has been added on `feature/music-playback`:
- Application owns the ordered playback plan and finite/infinite round counters.
- `self.music.control` accepts either `song_id` or comma-separated `song_ids`, plus `repeat_count` and `loop`.
- The existing MusicPlayer remains a single-track worker. Completion callbacks advance the plan; pause callbacks preserve it; stop cancels it; transport/audio failures abort it.
- Status reports plan size, current index, completed rounds, repeat count, and loop mode.
- A new plan replaces an active or paused plan by stopping the current track and starting the replacement after the old session drains.

Not yet verified:
- No ESP-IDF build has been run for this code change.
- No device flash or hardware playback test has been run.
- In particular, verify callback sequencing when replacing an active plan, and reminder/wake-word interruptions at track boundaries before treating the feature as production-ready.
