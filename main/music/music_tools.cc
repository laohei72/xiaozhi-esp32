#include "music_tools.h"

#include <string>

#include <cJSON.h>

#include "application.h"
#include "cjson_utils.h"
#include "dfplayer_controller.h"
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

ToolResult ParseLocalPlayerResult(const std::string& json) {
    CJsonUniquePtr root(cJSON_Parse(json.c_str()));
    if (root == nullptr || !cJSON_IsObject(root.get())) {
        return std::unexpected("本地播放器返回了无效结果");
    }
    return root.release();
}

}  // namespace

void RegisterMusicTools() {
    auto& mcp_server = McpServer::GetInstance();
    auto& app = Application::GetInstance();

    Property query("query", kPropertyTypeString, std::string());
    query.SetMaxLength(128);
    Property offset("offset", kPropertyTypeInteger, 0, 0, 100000);
    Property limit("limit", kPropertyTypeInteger, 10, 1, 10);

    mcp_server.AddTool(
        "self.music.list",
        "Read the local music-library snapshot. For a request to list/show the catalogue or song names, "
        "call with query omitted and use the default page (offset=0, limit=10). Each response contains "
        "up to ten songs, total count, offset, page, has_more, and next_offset. If has_more is true, "
        "continue by calling this tool again with offset set to the exact next_offset returned and "
        "limit=10; repeat until has_more=false. Never request more than ten catalogue entries in one "
        "call. Present the pages to the user in order and do not skip or duplicate entries. When the "
        "user only asks how many songs are in the library, report count and do not read out the page. "
        "For a named-song request, call with query set to the requested title; this returns at most "
        "five matching candidates with exact opaque song IDs. Match plausible speech-recognition "
        "homophones or small transcription errors against those candidates. If one candidate is "
        "plausible but ambiguous, ask the user to confirm it. If no candidate is returned, say the "
        "song was not found in the local library and ask whether the user wants an external search; "
        "never search externally unless explicitly asked. If the user says 'in my library', never use "
        "external search. For a casual request such as 'play a song', call with query='*' to receive "
        "one randomly selected local song. Use only exact song IDs returned here when calling "
        "self.music.control or creating a music reminder; never invent or modify an ID. If status is "
        "'loading', retry self.music.list once within the same user request. Do not call control or "
        "create a music reminder until status='ready' supplies the exact song ID. If status is "
        "'unavailable', respect the cooldown and report that the home music server is temporarily unavailable.",
        PropertyList({query, offset, limit}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpList(
                properties["query"].value<std::string>(),
                properties["offset"].value<int>(),
                properties["limit"].value<int>(), result, error);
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
        "Control music playback from the home music server. Supported actions are play, pause, resume, and stop. For every named-song request, call self.music.list with query set to the requested title and use only exact song_id values returned by that query. Never guess IDs or silently substitute another song. For play, provide either song_id for one song or song_ids as an ordered comma-separated list of up to 20 exact IDs; do not provide both. repeat_count is the number of complete list rounds (1-99, default 1). For example, three songs A,B,C with repeat_count=2 play A,B,C,A,B,C. A single song with repeat_count=3 plays it three times. Set loop=true only when the user explicitly asks for continuous looping; loop=true requires repeat_count=1. A new play plan replaces the previous plan, including a currently playing or paused plan. Pause and resume preserve the current track position and remaining plan. Stop cancels the entire plan. Music shares the speaker with Xiaozhi and reminders; firmware arbitrates audio ownership. A plan starts only after the current voice conversation and higher-priority reminder/audio work have finished. After accepting a play request, give at most one short confirmation and do not continue the conversation. The firmware closes the current voice session after that confirmation and starts playback after reaching Idle. For a generic request, choose one song from the returned list. The plan holds up to 20 ordered songs; finite repeat is limited to 99 rounds. Do not simulate looping by repeatedly calling this tool. A successful result means the plan was accepted, not that playback has completed. Do not repeatedly call the tool for the same accepted request. This tool controls network/server music only; never use it for the DFPlayer Mini TF-card player. Use self.music.local_control for local TF-card playback.",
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
        "Get the current network/server music playback state, current song, confirmed resume offset, and playback-plan progress. Use this when the user asks whether network music is playing, paused, or stopped, or asks about the active network playlist/repeat count. This does not report the DFPlayer Mini local TF-card player; use self.music.local_status for that. The resume offset is a confirmed byte position saved after the audio output queue drains, not a live elapsed-time counter. Status includes plan_active, playlist_size, current_track_index, completed_rounds, repeat_count, and loop. Use self.music.history for recent network playback records, including completed, stopped, failed, and interrupted tracks.",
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
        "Read recent network/server music playback history, newest first. Returns up to 100 records with song title, start/end Unix timestamps, actual played duration in milliseconds, result, and counts of reminder interruptions, voice-conversation interruptions, and manual pauses. Pause/resume, wake-word conversations, and reminder interruptions remain one logical record; paused time is excluded. Use this tool when the user asks what network songs were played or requests network playback history. This is historical data, not the current playback state; use self.music.status for current network music state.",
        PropertyList({history_limit}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpHistory(
                properties["limit"].value<int>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    Property local_action("action", kPropertyTypeString);
    local_action.SetMaxLength(16);
    Property local_value("value", kPropertyTypeInteger, 1, 0, 3000);
    mcp_server.AddTool(
        "self.music.local_control",
        "Control the DFPlayer Mini local TF-card player only; this is separate from network/server music controlled by self.music.control. Supported action values: play, pause, resume, stop, next, previous, set_volume. For play, value is the track number (1-3000). For set_volume, value is the volume (0-30). For pause, resume, stop, next, and previous, value is ignored. Do not use this tool for songs in the home network music server. A successful command response may mean the command was sent, not that playback completion was confirmed.",
        PropertyList({local_action, local_value}),
        [](const PropertyList& properties) -> ToolResult {
            const std::string action = properties["action"].value<std::string>();
            const int value = properties["value"].value<int>();
            auto& player = DFPlayerController::GetInstance();

            if (action == "play") {
                if (value < 1 || value > 3000) {
                    return std::unexpected("play 的 value 必须是 1 到 3000 之间的曲目编号");
                }
                return ParseLocalPlayerResult(player.Play(static_cast<uint16_t>(value)));
            }
            if (action == "pause") return ParseLocalPlayerResult(player.Pause());
            if (action == "resume") return ParseLocalPlayerResult(player.Resume());
            if (action == "stop") return ParseLocalPlayerResult(player.Stop());
            if (action == "next") return ParseLocalPlayerResult(player.Next());
            if (action == "previous") return ParseLocalPlayerResult(player.Previous());
            if (action == "set_volume") {
                if (value < 0 || value > 30) {
                    return std::unexpected("set_volume 的 value 必须是 0 到 30 之间的音量");
                }
                return ParseLocalPlayerResult(player.SetVolume(value));
            }
            return std::unexpected("不支持的本地音乐 action；可用值：play、pause、resume、stop、next、previous、set_volume");
        });

    mcp_server.AddTool(
        "self.music.local_status",
        "Query the DFPlayer Mini local TF-card player only. Returns initialization state, TF-card presence, online-device count, BUSY pin/player state and volume. This does not report network/server music; use self.music.status for network playback state.",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            return ParseLocalPlayerResult(DFPlayerController::GetInstance().Status());
        });
}
