#include "music_tools.h"

#include <string>

#include <cJSON.h>

#include "application.h"
#include "cjson_utils.h"
#include "mcp_server.h"

namespace {

ToolResult ParseApplicationResult(bool success, const std::string& json,
                                  const std::string& error) {
    if (!success) {
        return std::unexpected(error);
    }

    CJsonUniquePtr root(cJSON_Parse(json.c_str()));
    if (root == nullptr || !cJSON_IsObject(root.get())) {
        return std::unexpected("The music subsystem returned an invalid result.");
    }
    return root.release();
}

}  // namespace

void RegisterMusicTools() {
    auto& mcp_server = McpServer::GetInstance();
    auto& app = Application::GetInstance();

    mcp_server.AddTool(
        "self.music.list",
        "List songs available from the user's home music server. This is the user's primary "
        "music source. Whenever the user asks to play a named song, search the local library with "
        "this tool FIRST, before using any internet, web, or external music-search tool. Compare "
        "the requested title with the returned local song titles, including plausible speech-"
        "recognition homophones or small transcription errors. If one local title is a plausible "
        "match but not an unambiguous exact match, ask the user to confirm that candidate instead "
        "of searching the internet. If the requested song is not in the local library, say so and "
        "ask whether the user wants an external search; do not start an external search unless "
        "the user explicitly asks for one. If the user says 'in my library' or equivalent, never "
        "use an external search. Each song includes an opaque song_id and title. Use the exact "
        "song_id returned here when calling self.music.control with action=play; never invent or "
        "modify an ID. If the result status is 'loading', the ESP32 is completing an asynchronous "
        "first fetch. Retry self.music.list once within the same user request before telling the "
        "user to wait. Do not call self.music.control or create a music reminder until a "
        "status='ready' result supplies the exact song_id. Do not retry in an unbounded loop. If "
        "the second result is still 'loading', explain that lookup is still in progress and ask "
        "the user to try again. If the result status is 'unavailable', do not retry during the "
        "cooldown and tell the user the home music server is temporarily unavailable. Do not "
        "claim a song is "
        "available until it appears in a status='ready' result. "
        "For a casual request such as 'play a song', choose one available song yourself and "
        "immediately call self.music.control(action='play') with its exact song_id. Do not ask "
        "the user to choose, do not read song titles aloud, and do not narrate the full list. "
        "Only report the number of songs when the user asks how large the library is. Read song "
        "titles only when the user explicitly asks to hear or see the full list.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpList(result, error);
            return ParseApplicationResult(success, result, error);
        });

    mcp_server.AddTool(
        "self.music.refresh",
        "Explicitly refresh the home music library from the music server. Use this tool only when the user asks to refresh or update the library, or explicitly asks to check for newly added songs. This starts one asynchronous refresh and returns immediately. On success, the firmware replaces the in-memory song snapshot; on failure, the previous snapshot is kept. Do not call self.music.refresh for ordinary song lookup or playback. After starting a refresh, tell the user it is in progress; a later self.music.list call reads the latest completed snapshot.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpRefresh(result, error);
            return ParseApplicationResult(success, result, error);
        });

    Property action("action", kPropertyTypeString);
    action.SetMaxLength(16);
    Property song_id("song_id", kPropertyTypeString, std::string());
    song_id.SetMaxLength(96);
    Property song_ids("song_ids", kPropertyTypeString, std::string());
    song_ids.SetMaxLength(2000);
    Property repeat_count("repeat_count", kPropertyTypeInteger, 1, 1, 99);
    Property loop("loop", kPropertyTypeBoolean, false);

    mcp_server.AddTool(
        "self.music.control",
        "Control music playback from the home music server. Supported actions are play, pause, resume, and stop. For every named-song request, call self.music.list first and use only exact song_id values returned by that tool. Never guess IDs or silently substitute another song. For play, provide either song_id for one song or song_ids as an ordered comma-separated list of up to 20 exact IDs; do not provide both. repeat_count is the number of complete list rounds (1-99, default 1). For example, three songs A,B,C with repeat_count=2 play A,B,C,A,B,C. A single song with repeat_count=3 plays it three times. Set loop=true only when the user explicitly asks for continuous looping; loop=true requires repeat_count=1. A new play plan replaces the previous plan, including a currently playing or paused plan. Pause and resume preserve the current track position and remaining plan. Stop cancels the entire plan. Music shares the speaker with Xiaozhi and reminders; firmware arbitrates audio ownership. A plan starts only after the current voice conversation and higher-priority reminder/audio work have finished. After accepting a play request, give at most one short confirmation and do not continue the conversation. The firmware closes the current voice session after that confirmation and starts playback after reaching Idle. For a generic request, choose one song from the returned list. The plan holds up to 20 ordered songs; finite repeat is limited to 99 rounds. Do not simulate looping by repeatedly calling this tool. A successful result means the plan was accepted, not that playback has completed. Do not repeatedly call the tool for the same accepted request.",
        PropertyList({action, song_id, song_ids, repeat_count, loop}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpControl(
                properties["action"].value<std::string>(),
                properties["song_id"].value<std::string>(),
                properties["song_ids"].value<std::string>(),
                properties["repeat_count"].value<int>(),
                properties["loop"].value<bool>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    mcp_server.AddTool(
        "self.music.status",
        "Get the current music playback state, current song, confirmed resume offset, and playback-plan progress. Use this when the user asks whether music is playing, paused, or stopped, or asks about the active playlist/repeat count. The resume offset is a confirmed byte position saved after the audio output queue drains, not a live elapsed-time counter. Status includes plan_active, playlist_size, current_track_index, completed_rounds, repeat_count, and loop. Use self.music.history for recent playback records, including completed, stopped, failed, and interrupted tracks.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpStatus(result, error);
            return ParseApplicationResult(success, result, error);
        });
    Property history_limit("limit", kPropertyTypeInteger, 20, 1, 100);
    mcp_server.AddTool(
        "self.music.history",
        "Read recent local music playback history, newest first. Returns up to 100 records with song title, start/end Unix timestamps, actual played duration in milliseconds, result, and counts of reminder interruptions, voice-conversation interruptions, and manual pauses. Pause/resume, wake-word conversations, and reminder interruptions remain one logical record; paused time is excluded. Use this tool when the user asks what songs were played or requests playback history. This is historical data, not the current playback state; use self.music.status for current state.",
        PropertyList({history_limit}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpHistory(
                properties["limit"].value<int>(), result, error);
            return ParseApplicationResult(success, result, error);
        });
}
