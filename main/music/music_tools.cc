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
        "List songs available from the user's home music server. Call this when the user asks "
        "what music is available, asks to choose a song, or requests playback but the song is "
        "not identified. Each song includes an opaque song_id and title. Use the exact song_id "
        "returned here when calling self.music.control with action=play; never invent or modify "
        "an ID. If the result status is 'loading', the library download has started; wait briefly "
        "and call self.music.list again to obtain the completed list. Do not claim a song is "
        "available until it appears in a status='ready' result. For a casual request such as "
        "'play a song', choose one available song yourself and immediately call "
        "self.music.control(action='play') with its exact song_id. Do not ask the user to choose, "
        "do not read song titles aloud, and do not narrate the full list. Only report the number "
        "of songs when the user asks how large the library is. Read song titles only when the "
        "user explicitly asks to hear or see the full list.",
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

    mcp_server.AddTool(
        "self.music.control",
        "Control music playback from the home music server. Supported action values are "
        "'play', 'pause', 'resume', and 'stop'. For 'play', first call self.music.list and pass "
        "the exact song_id for the requested title. Never guess a song ID or play a different "
        "song when the requested title is ambiguous; ask the user to clarify. For pause, resume, "
        "and stop, song_id is not needed. Music shares the speaker with Xiaozhi and reminders: "
        "the firmware arbitrates audio ownership. For action=play, the firmware accepts one "
        "pending song request even during a voice conversation, notification, or reminder; it "
        "starts only after the device has fully returned to Idle and all higher-priority reminder "
        "and audio work has finished. After a play request is accepted, give at most one short "
        "confirmation (for example, '好的，马上播放。'); do not ask another question or continue "
        "the conversation. The firmware closes the current voice session after that confirmation "
        "finishes and starts playback only after the channel is truly closed and the device reaches "
        "Idle. For a generic request to play a song, select one song from the returned list "
        "immediately instead of asking the user to name a song. A newer play request replaces "
        "the older pending selection. "
        "For action=stop, any pending play request is cancelled as well as stopping active music. "
        "Do not tell the user the request failed merely because playback is waiting for Idle. "
        "A successful result means the operation was accepted, not that playback has completed. "
        "Do not repeatedly call the tool for the same accepted request.",
        PropertyList({action, song_id}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpControl(
                properties["action"].value<std::string>(),
                properties["song_id"].value<std::string>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    mcp_server.AddTool(
        "self.music.status",
        "Get the current music playback state, current song, and last confirmed resume offset. "
        "Use this when the user asks whether music is playing, paused, or stopped. The resume "
        "offset is a confirmed byte position saved after the audio output queue drains; it is "
        "not a live elapsed-time counter.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpStatus(result, error);
            return ParseApplicationResult(success, result, error);
        });
}
