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
        "modify an ID. If the result status is 'loading', wait briefly and call self.music.list "
        "again. Do not claim a song is available until it appears in a status='ready' result. "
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
        "Control music playback from the home music server. Supported action values are "
        "'play', 'pause', 'resume', and 'stop'. For every named-song play request, call "
        "self.music.list first and search the local library before considering any external "
        "music-search tool. Do not invoke internet or external music search unless the user "
        "explicitly requests it or agrees after being told the title is absent locally. If speech "
        "recognition may have changed a title into a homophone, compare local titles and ask the "
        "user to confirm a plausible match. For 'play', pass only the exact song_id returned by "
        "self.music.list. Never guess an ID or silently substitute a different song. For pause, "
        "resume, and stop, song_id is not needed. Music shares the speaker with Xiaozhi and reminders: "
        "the firmware arbitrates audio ownership. For action=play, the firmware accepts one "
        "pending song request even during a voice conversation, notification, or reminder; it "
        "starts only after the device has fully returned to Idle and all higher-priority reminder "
        "and audio work has finished. After a play request is accepted, give at most one short "
        "confirmation (for example, '好的，马上播放。'); do not ask another question or continue "
        "the conversation. The firmware closes the current voice session after that confirmation "
        "finishes and starts playback only after the channel is truly closed and the device reaches "
        "Idle. For a generic request to play a song, select one song from the returned list "
        "A newer play request replaces the older pending selection. There is exactly ONE "
        "pending-play slot, not a multi-song queue: while the device is busy, at most one "
        "future song can be held, and each newer play request overwrites the previous pending "
        "selection. The currently playing song is separate from this one pending slot. If "
        "asked about queue capacity, say that only one pending song can be held; never describe "
        "the queue as unlimited or as holding many songs. Repeat, loop, and specified play-count "
        "playback are NOT implemented. If the user asks to play a song N times or continuously, "
        "explain that the current version can play it once only. Never claim that multiple "
        "repetitions have been scheduled, and do not simulate looping by repeatedly calling "
        "this tool. "
        "For action=stop, any pending play request is cancelled as well as stopping active music. "
        "Do not tell the user the request failed merely because playback is waiting for Idle. "
        "A successful result means the operation was accepted, not that playback has completed. "
        "Do not repeatedly call the tool for the same accepted request.",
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
        "Get the current music playback state, current song, and last confirmed resume offset. "
        "Use this when the user asks whether music is playing, paused, or stopped. The resume "
        "offset is a confirmed byte position saved after the audio output queue drains; it is "
        "not a live elapsed-time counter. The status may also report the single pending-play "
        "slot; this is not a multi-song queue. This tool does not provide playback history. "
        "Repeat/loop playback is not implemented.",        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpStatus(result, error);
            return ParseApplicationResult(success, result, error);
        });
}
