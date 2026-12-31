#include "music_tools.h"

#include <algorithm>

#include <string>
#include <vector>
#include <cstdlib>
#include <cctype>
#include <random>

#include <esp_random.h>

#include <cJSON.h>

#include "application.h"
#include "cjson_utils.h"
#include "dfplayer_controller.h"
#include "music_index_manager.h"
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

ToolResult ParseLocalPlayerResultWithAnnouncement(
    const std::string& json, const DFPlayerTrackRef& first_track,
    const std::string& prefix, const std::string& suffix) {
    CJsonUniquePtr root(cJSON_Parse(json.c_str()));
    if (root == nullptr || !cJSON_IsObject(root.get())) {
        return std::unexpected("本地播放器返回了无效结果");
    }
    const cJSON* status = cJSON_GetObjectItemCaseSensitive(root.get(), "status");
    if (!cJSON_IsString(status) || status->valuestring == nullptr ||
        std::string(status->valuestring) != "sent") {
        return root.release();
    }
    std::string title;
    if (!MusicIndexManager::GetTrackName(first_track.folder, first_track.track, title)) {
        return root.release();
    }
    const std::string announcement = prefix + title + suffix;
    cJSON_AddStringToObject(root.get(), "first_track_name", title.c_str());
    cJSON_AddStringToObject(root.get(), "announcement_text", announcement.c_str());
    return root.release();
}

}  // namespace

void RegisterMusicTools() {
    auto& mcp_server = McpServer::GetInstance();
    auto& app = Application::GetInstance();

    mcp_server.AddTool(
        "self.music.help",
        "当用户询问“我该怎样查音乐的各种记录”“音乐记录怎么查”“有哪些听歌统计”时，调用本工具。返回简短中文说明：说“查播放记录”查看最近网络歌曲播放历史；说“我最常听哪些歌”查看长期累计排名；说“最近我常听什么歌”查看最近30天排名；说“查我的听歌统计”查看整体偏好统计；说“把我最喜欢的前三首歌曲放一下”或“播放我最喜欢的三首歌”按长期排名播放前三首；说“把我最近常听的三首歌放一下”“把我最近常听的歌播放3首”或“播放我最近常听的三首歌”按最近30天排名播放三首。不要把查询历史和偏好统计混为一谈。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            CJsonUniquePtr root(cJSON_CreateObject());
            cJSON* commands = cJSON_CreateArray();
            if (!root || commands == nullptr) {
                if (commands != nullptr) cJSON_Delete(commands);
                return std::unexpected("无法创建音乐查询帮助。");
            }
            const char* phrases[] = {
                "查播放记录",
                "我最常听哪些歌",
                "最近我常听什么歌",
                "查我的听歌统计",
                "把我最喜欢的前三首歌曲放一下",
                "把我最近常听的三首歌放一下"
            };
            const char* meanings[] = {
                "查看最近网络歌曲播放历史",
                "查看长期累计播放排名",
                "查看最近30天播放排名",
                "查看整体音乐偏好统计",
                "按长期累计排名播放前三首，网络曲库和TF卡混合播放",
                "按最近30天排名播放三首，网络曲库和TF卡混合播放"
            };
            for (size_t i = 0; i < sizeof(phrases) / sizeof(phrases[0]); ++i) {
                cJSON* item = cJSON_CreateObject();
                if (item == nullptr) {
                    cJSON_Delete(commands);
                    return std::unexpected("无法创建音乐查询帮助项。");
                }
                cJSON_AddStringToObject(item, "say", phrases[i]);
                cJSON_AddStringToObject(item, "meaning", meanings[i]);
                cJSON_AddItemToArray(commands, item);
            }
            cJSON_AddItemToObject(root.get(), "commands", commands);
            return root.release();
        });

    static Property query("query", kPropertyTypeString, std::string());
    query.SetMaxLength(128);
    static Property offset("offset", kPropertyTypeInteger, 0, 0, 100000);
    static Property limit("limit", kPropertyTypeInteger, 10, 1, 10);

    mcp_server.AddTool(
        "self.music.list",
        "Read the song catalogue from the home LAN music server (the computer-hosted network music server), not the DFPlayer TF card. For a request to list/show the catalogue or song names, "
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
        "song was not found in the home LAN music server catalogue and ask whether the user wants an external search; "
        "never search externally unless explicitly asked. If the user says 'in my library', never use "
        "external search. For a casual request such as 'play a song', call with query='*' to receive "
        "one randomly selected song from the home LAN music server. Use only exact song IDs returned here when calling "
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
        "Explicitly refresh the song catalogue from the home LAN music server. Use this tool only when the user asks to refresh or update the library, or explicitly asks to check for newly added songs. This starts one asynchronous refresh and returns immediately. On success, the firmware replaces the in-memory song snapshot; on failure, the previous snapshot is kept. Do not call self.music.refresh for ordinary song lookup or playback. After starting a refresh, tell the user it is in progress; a later self.music.list call reads the latest completed snapshot.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpRefresh(result, error);
            return ParseApplicationResult(success, result, error);
        });

    static Property action("action", kPropertyTypeString);
    action.SetMaxLength(16);
    static Property song_id("song_id", kPropertyTypeString, std::string());
    song_id.SetMaxLength(96);
    static Property song_ids("song_ids", kPropertyTypeString, std::string());
    song_ids.SetMaxLength(2000);
    static Property repeat_count("repeat_count", kPropertyTypeInteger, 1, 1, 99);
    static Property loop("loop", kPropertyTypeBoolean, false);

    mcp_server.AddTool(
        "self.music.control",
        "Control music playback. Supported actions are play, play_favorites, play_recent, pause, resume, and stop. Use play_favorites when the user says “把我最喜欢的前三首歌曲放一下” or “播放我最喜欢的三首歌”; it plays up to three songs ranked by long-term cumulative preference. Use play_recent when the user says “把我最近常听的三首歌放一下”, “把我最近常听的歌播放3首”, or “播放我最近常听的三首歌”; it plays up to three songs ranked by the last 30 days. Both recommendation actions combine the network music library and TF-card library, preserve the merged ranking order, skip tracks unavailable from one source, and continue with available tracks from the other source. If one entire source is unavailable, briefly state that it was skipped; do not cancel playback from the other source. Recommendation playback is excluded from preference statistics. Read the returned message field as one brief pre-play announcement, especially when a source is unavailable. For ordinary play, pause, resume, and stop actions, continue using the existing network playback behavior. For every named-song request, call self.music.list with query set to the requested title and use only exact song_id values returned by that query. Never guess IDs or silently substitute another song. For play, provide either song_id for one song or song_ids as an ordered comma-separated list of up to 20 exact IDs; do not provide both. repeat_count is the number of complete list rounds (1-99, default 1). For example, three songs A,B,C with repeat_count=2 play A,B,C,A,B,C. A single song with repeat_count=3 plays it three times. Set loop=true only when the user explicitly asks for continuous looping; loop=true requires repeat_count=1. A new play plan replaces the previous plan, including a currently playing or paused plan. Pause and resume preserve the current track position and remaining plan. Stop cancels the entire plan. Music shares the speaker with Xiaozhi and reminders; firmware arbitrates audio ownership. A plan starts only after the current voice conversation and higher-priority reminder/audio work have finished. After accepting a play request, give at most one short confirmation and do not continue the conversation. The firmware closes the current voice session after that confirmation and starts playback after reaching Idle. For a generic request, choose one song from the returned list. The plan holds up to 20 ordered songs; finite repeat is limited to 99 rounds. Do not simulate looping by repeatedly calling this tool. Each track gets one initial start attempt plus at most two retries. If all three attempts fail, the firmware records the track as skipped and automatically continues with the next track; one failed track must never abort or pause the whole playlist. Status reports current_track_retries and skipped_tracks. A successful result means the plan was accepted, not that playback has completed. Do not repeatedly call the tool for the same accepted request. The ordinary play action controls network/server music only; the two recommendation actions above are the exception and automatically combine network and TF-card sources. For direct TF-card playback through the ESP32's external DFPlayer Mini hardware and its dedicated speaker, use self.music.local_control.",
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
        "Get the current network/server music playback state, current song, confirmed resume offset, and playback-plan progress. Use this when the user asks whether network music is playing, paused, or stopped, or asks about the active network playlist/repeat count. This does not report the DFPlayer Mini local TF-card player; use self.music.local_status for the DFPlayer Mini TF-card hardware. The resume offset is a confirmed byte position saved after the audio output queue drains, not a live elapsed-time counter. Status includes plan_active, playlist_size, current_track_index, completed_rounds, repeat_count, and loop. Use self.music.history for recent network playback records, including completed, stopped, failed, and interrupted tracks.",
        PropertyList(),
        [&app](const PropertyList&) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpStatus(result, error);
            return ParseApplicationResult(success, result, error);
        });

    static Property history_limit("limit", kPropertyTypeInteger, 20, 1, 100);
    mcp_server.AddTool(
        "self.music.history",
        "Read recent network/server music playback history, newest first. Returns up to 100 records with song title, start/end Unix timestamps, actual played duration in milliseconds, result, and counts of reminder interruptions, voice-conversation interruptions, and manual pauses. Use this tool when the user says “查播放记录” or asks which network songs were played. This is playback history, not preference ranking or current playback state.",
        PropertyList({history_limit}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpHistory(
                properties["limit"].value<int>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    static Property preference_view("view", kPropertyTypeString, std::string("top"));
    preference_view.SetMaxLength(8);
    static Property preference_period("period", kPropertyTypeString, std::string("all"));
    preference_period.SetMaxLength(8);
    static Property preference_limit("limit", kPropertyTypeInteger, 10, 1, 100);
    mcp_server.AddTool(
        "self.music.preferences",
        "查询网络音乐和TF卡合并后的歌曲偏好统计。用户说“我最常听哪些歌”时使用view=top、period=all；说“最近我常听什么歌”时使用view=top、period=30d；说“查我的听歌统计”时查询整体累计排名。view=recent返回最近30天播放记录（新到旧），包含播放来源和实际计时。歌曲标题完全相同才合并统计。提醒自动播放不参与偏好统计。统计数据不可用时只影响本工具，不影响播放。",
        PropertyList({preference_view, preference_period, preference_limit}),
        [&app](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = app.MusicMcpPreferences(
                properties["view"].value<std::string>(),
                properties["period"].value<std::string>(),
                properties["limit"].value<int>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    static Property local_query("query", kPropertyTypeString, std::string());
    local_query.SetMaxLength(128);
    static Property local_offset("offset", kPropertyTypeInteger, 0, 0, 100000);
    static Property local_limit("limit", kPropertyTypeInteger, 10, 1, 10);
    mcp_server.AddTool(
        "self.music.local_list",
        "查询已经导入ESP32 LittleFS的DFPlayer TF卡歌曲名称索引。**这是TF卡本地曲库，不是电脑局域网网络音乐曲库。** 用户询问TF卡有哪些歌曲、按名称查找TF卡歌曲，或要求播放一首有名字的TF卡歌曲时，必须先调用本工具；不得用self.music.list代替。按歌名查找时将query设为用户说出的歌曲名称，本工具最多返回5个候选，匹配歌曲名称或目录名称；结合候选中的name、folder、track判断语音识别的同音字或小幅转写错误。若候选不唯一，先向用户确认，不得猜测。若用户要求列出曲库，query留空，每次最多返回10首；has_more=true时，下一次调用必须使用上次返回的next_offset，limit保持10，直到has_more=false。**严禁一次性请求或输出全部歌曲。** 用户要求随机播放时，不要分页查询或自行猜测歌曲；直接调用 self.music.local_control 的 play_random。随机播放单首时 count=1，随机播放整个已导入曲库时 count=0 或省略。用户说“播放所有歌曲”或“播放全部”时，本工具没有全曲库播放能力：不得把第一页或前20首冒充全部歌曲，不得拼凑不完整队列或调用播放控制；应明确告知目前不支持。找到用户明确指定的歌曲后，调用self.music.local_control action=play_folder，folder使用候选的folder，value使用候选的track。索引尚未导入时，告知用户先通过电脑浏览器导入song_index.json。",
        PropertyList({local_query, local_offset, local_limit}),
        [](const PropertyList& properties) -> ToolResult {
            std::string result;
            std::string error;
            const bool success = MusicIndexManager::List(
                properties["query"].value<std::string>(),
                properties["offset"].value<int>(),
                properties["limit"].value<int>(), result, error);
            return ParseApplicationResult(success, result, error);
        });

    static Property local_action("action", kPropertyTypeString);
    local_action.SetMaxLength(24);
    static Property local_value("value", kPropertyTypeInteger, -1, -1, 3000);
    static Property local_folder("folder", kPropertyTypeInteger, 0, 0, 99);
    static Property local_tracks("tracks", kPropertyTypeString, std::string());
    local_tracks.SetMaxLength(80);
    static Property local_playlist("playlist", kPropertyTypeString, std::string());
    local_playlist.SetMaxLength(256);
    static Property local_random_count("count", kPropertyTypeInteger, 0, 0, 2048);
    static Property local_repeat_count("repeat_count", kPropertyTypeInteger, 1, 1, 99);
    mcp_server.AddTool(
        "self.music.local_control",
        "控制 ESP32 外接的 DFPlayer Mini 硬件 MP3 播放器。音乐文件必须来自插入 DFPlayer 的 TF 卡，并由 DFPlayer 的独立扬声器播放；这不是电脑局域网音乐服务器，也不是小智云端在线音乐。用户提到 TF 卡、插卡、DFPlayer、硬件 MP3、本机播放器或独立扬声器时，必须调用本工具，严禁调用 self.music.list、self.music.control 或云端音乐播放能力。支持 action：play、play_folder、play_folder_sequence、play_sequence、play_random、folder_count、folder_tracks、pause、resume、stop、next、previous、set_volume、sleep、wake。play 用于根目录，value 是曲目编号（1-3000），play/play_folder/set_volume 必须显式提供 value，不允许缺失参数自动补成曲目1或音量0；play_folder 用于数字前缀目录，folder 是目录名前两位数字（01-99），value 是文件名前三位数字（001-255），例如 01-cijiumen/002-春晓.mp3 调用 action=play_folder、folder=1、value=2；play_folder_sequence 用于兼容同一目录内1到20首曲目，folder 是目录编号，tracks 是逗号分隔的曲目编号；play_sequence 用于跨目录指定顺序播放1到20首，playlist 是 folder:track 格式的逗号分隔列表，例如 01:002,01:005,02:003；play_random 用于从已导入的全部TF卡曲目中随机排列后播放，count=1表示随机选一首，count=0或省略表示随机播放全部已导入曲目；可选 repeat_count（1-99，默认1）表示整组完整播放的轮数，例如 tracks=2,3 且 repeat_count=3 时，实际顺序为002、003、002、003、002、003；若用户提供歌曲名称，必须先调用 self.music.local_list 搜索歌曲并使用返回的准确 folder、track 编号，不得猜测。用户要求随机播放时调用 play_random，不需要先调用 local_list；不得把索引第一页当作随机结果。若用户说“播放所有歌曲/全部播放”，当前不支持全曲库播放：明确告知暂不支持，不得将第一页、前20首或某个目录的曲目冒充全部歌曲，也不得调用 play_folder_sequence。只有用户明确指定歌曲/顺序，或明确要求随机播放时，才执行对应播放 action；跨目录指定顺序使用 play_sequence，随机播放使用 play_random；参数不完整或含糊时不执行。每首曲目首次启动加最多两次重试，三次仍未启动则跳过并继续下一首；用户停止或提交新的播放请求会取消/替换整个队列；play 和 play_folder 可选 repeat_count（1-99，默认1），用于同一首歌完整播放指定次数，完成后自动停止；0x42返回值只代表DFPlayer报告的状态，不代表实际发声已确认；GPIO38原始电平仅作诊断，不作为播放或结束确认。播放时间仅为估算，不得用固定时长推断歌曲完成；folder_count 查询TF卡根目录下的文件夹总数；folder_tracks 查询 folder 指定目录内的曲目数量；next/previous 在文件夹模式下按当前目录曲目数量计算下一首/上一首，并通过0x0F重新指定播放；set_volume 时 value 是音量（0-30）；其他 action 忽略 value 和 folder。sleep 用于用户明确要求 DFPlayer 进入低功耗休眠：先停止TF卡播放，再发送0x0A休眠命令；该操作仅确认命令已发送，实际功耗变化以用户电流表读数为准。wake 发送0x0B唤醒命令，等待模块恢复并查询TF卡数量确认响应；唤醒后才能继续播放。播放第 N 首歌时直接传入 N，不要查询网络曲库，也不要创建网络音乐播放计划。必须保留本次运行期间最后播放的曲目编号：pause 后 resume 使用 DFPlayer 恢复命令；stop 后用户说“继续播放”时，重新从上次曲目开始播放，不能擅自改成第一首。用户说“暂停”必须调用 pause；用户说“停止/彻底停止”必须调用 stop。播放命令返回 status=sent 且包含 announcement_text 时，必须在当前语音回复中原样说出 announcement_text，作为开始播放前的简短确认；不得只说“歌已经放起来了”，不得声称已经确认实际出声。该字段只用于本次新播放请求，不用于暂停、恢复、停止等控制操作。成功响应可能只代表命令已发送，不代表歌曲已经播放完成。",
        PropertyList({local_action, local_value, local_folder, local_tracks, local_playlist, local_random_count, local_repeat_count}),
        [&app](const PropertyList& properties) -> ToolResult {
            const std::string action = properties["action"].value<std::string>();
            if (action == "play" || action == "play_folder" ||
                action == "play_folder_sequence" || action == "play_sequence" ||
                action == "play_random" || action == "stop") {
                app.MusicMcpCancelRecommendations();
            }
            const int value = properties["value"].value<int>();
            const int folder = properties["folder"].value<int>();
            const std::string tracks_text = properties["tracks"].value<std::string>();
            const std::string playlist_text = properties["playlist"].value<std::string>();
            const int random_count = properties["count"].value<int>();
            const int repeat_count = properties["repeat_count"].value<int>();
            auto& player = DFPlayerController::GetInstance();

            if (action == "play") {
                if (value < 1 || value > 3000) {
                    return std::unexpected("play 的 value 必须是 1 到 3000 之间的曲目编号");
                }
                if (repeat_count < 1 || repeat_count > 99) return std::unexpected("repeat_count 必须是 1 到 99");
                return ParseLocalPlayerResult(player.Play(static_cast<uint16_t>(value), static_cast<uint8_t>(repeat_count)));
            }
            if (action == "play_folder") {
                if (folder < 1 || folder > 99) return std::unexpected("play_folder 的 folder 必须是 1 到 99");
                if (value < 1 || value > 255) return std::unexpected("play_folder 的 value 必须是 1 到 255");
                if (repeat_count < 1 || repeat_count > 99) return std::unexpected("repeat_count 必须是 1 到 99");
                const DFPlayerTrackRef first{static_cast<uint8_t>(folder), static_cast<uint8_t>(value)};
                const std::string result = player.PlayFolder(first.folder, first.track, static_cast<uint8_t>(repeat_count));
                const std::string suffix = repeat_count > 1
                    ? "》，这首会播放" + std::to_string(repeat_count) + "遍。"
                    : "》，现在放给你听。";
                return ParseLocalPlayerResultWithAnnouncement(result, first, "好的，现在为你播放《", suffix);
            }
            if (action == "play_folder_sequence") {
                if (folder < 1 || folder > 99) return std::unexpected("play_folder_sequence 的 folder 必须是 1 到 99");
                std::vector<uint8_t> tracks;
                const char* cursor = tracks_text.c_str();
                while (*cursor != '\0') {
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    if (*cursor == '\0') break;
                    char* end = nullptr;
                    const long track = std::strtol(cursor, &end, 10);
                    if (end == cursor || track < 1 || track > 255) {
                        return std::unexpected("tracks 必须是逗号分隔的1到255之间的曲目编号");
                    }
                    tracks.push_back(static_cast<uint8_t>(track));
                    if (tracks.size() > 20) return std::unexpected("一次最多指定20首曲目");
                    cursor = end;
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    if (*cursor == ',') {
                        ++cursor;
                        if (*cursor == '\0') return std::unexpected("tracks 末尾不能有逗号");
                    } else if (*cursor != '\0') {
                        return std::unexpected("tracks 中的曲目编号必须用英文逗号分隔");
                    }
                }
                if (tracks.empty()) return std::unexpected("play_folder_sequence 必须提供 tracks，例如 2,3,5");
                if (repeat_count < 1 || repeat_count > 99) return std::unexpected("repeat_count 必须是 1 到 99");
                const DFPlayerTrackRef first{static_cast<uint8_t>(folder), tracks.front()};
                const std::string result = player.PlayFolderSequence(static_cast<uint8_t>(folder), tracks, static_cast<uint8_t>(repeat_count));
                return ParseLocalPlayerResultWithAnnouncement(result, first, "接下来先播放《", "》。");
            }
            if (action == "play_sequence") {
                std::vector<DFPlayerTrackRef> playlist;
                const char* cursor = playlist_text.c_str();
                while (*cursor != '\0') {
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    if (*cursor == '\0') break;
                    char* end = nullptr;
                    const long folder_number = std::strtol(cursor, &end, 10);
                    if (end == cursor || folder_number < 1 || folder_number > 99) {
                        return std::unexpected("playlist 每项必须使用 folder:track 格式，例如 01:002,02:003");
                    }
                    cursor = end;
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    if (*cursor != ':') return std::unexpected("playlist 每项必须使用 folder:track 格式，例如 01:002,02:003");
                    ++cursor;
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    const long track_number = std::strtol(cursor, &end, 10);
                    if (end == cursor || track_number < 1 || track_number > 255) {
                        return std::unexpected("playlist 中曲目编号必须为 1 到 255");
                    }
                    playlist.push_back({static_cast<uint8_t>(folder_number), static_cast<uint8_t>(track_number)});
                    if (playlist.size() > 20) return std::unexpected("一次最多指定20首曲目");
                    cursor = end;
                    while (std::isspace(static_cast<unsigned char>(*cursor))) ++cursor;
                    if (*cursor == ',') {
                        ++cursor;
                        if (*cursor == '\0') return std::unexpected("playlist 末尾不能有逗号");
                    } else if (*cursor != '\0') {
                        return std::unexpected("playlist 各项必须使用英文逗号分隔");
                    }
                }
                if (playlist.empty()) return std::unexpected("play_sequence 必须提供 playlist，例如 01:002,02:003");
                if (repeat_count < 1 || repeat_count > 99) return std::unexpected("repeat_count 必须是 1 到 99");
                const DFPlayerTrackRef first = playlist.front();
                const std::string result = player.PlaySequence(playlist, static_cast<uint8_t>(repeat_count));
                return ParseLocalPlayerResultWithAnnouncement(result, first, "接下来先播放《", "》。");
            }
            if (action == "play_random") {
                if (random_count < 0 || random_count > 2048) return std::unexpected("count 必须是 0 到 2048，0表示整个曲库");
                if (repeat_count < 1 || repeat_count > 99) return std::unexpected("repeat_count 必须是 1 到 99");
                std::vector<DFPlayerTrackRef> playlist;
                std::string error;
                if (!MusicIndexManager::GetAllTracks(playlist, error)) return std::unexpected(error);
                if (random_count > 0 && static_cast<size_t>(random_count) > playlist.size()) {
                    return std::unexpected("count 超过已导入的歌曲总数");
                }
                std::minstd_rand generator(esp_random());
                std::shuffle(playlist.begin(), playlist.end(), generator);
                if (random_count > 0) playlist.resize(static_cast<size_t>(random_count));
                const DFPlayerTrackRef first = playlist.front();
                const std::string result = player.PlaySequence(playlist, static_cast<uint8_t>(repeat_count));
                if (random_count == 1) {
                    const std::string suffix = repeat_count > 1
                        ? "》，这首会播放" + std::to_string(repeat_count) + "遍。"
                        : "》，现在放给你听。";
                    return ParseLocalPlayerResultWithAnnouncement(result, first, "给你挑了一首《", suffix);
                }
                return ParseLocalPlayerResultWithAnnouncement(result, first, "随机歌单已经排好，先听《", "》。");
            }
            if (action == "folder_count") return ParseLocalPlayerResult(player.QueryFolderCount());
            if (action == "folder_tracks") {
                if (folder < 1 || folder > 99) return std::unexpected("folder_tracks 的 folder 必须是 1 到 99");
                return ParseLocalPlayerResult(player.QueryFolderTrackCount(static_cast<uint8_t>(folder)));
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
            if (action == "sleep") return ParseLocalPlayerResult(player.Sleep());
            if (action == "wake") return ParseLocalPlayerResult(player.Wake());
            return std::unexpected("不支持的本地音乐 action；可用值：play、play_folder、play_folder_sequence、play_sequence、play_random、folder_count、folder_tracks、pause、resume、stop、next、previous、set_volume、sleep、wake");
        });

    mcp_server.AddTool(
        "self.music.local_status",
        "查询 ESP32 外接 DFPlayer Mini 硬件 MP3 播放器的缓存状态。**本工具只读取固件缓存快照，不发送 UART 查询命令，不得打断正在进行的播放。** 播放状态来自后台监控任务最近一次有效的 0x42 模块报告，可能滞后；若 player_reported_state=playing，只能表述为“DFPlayer模块报告播放中，实际播放未确认”，不得直接断言正在出声。playback_confirmed 始终为 false、playback_confirmation=unknown、is_playing=null，表示固件没有进行声学检测；若 sequence_state=starting/active 但播放状态未确认，应如实报告未能确认播放，不得虚报成功。status_source=cached_snapshot_no_uart_query 表示本次状态查询没有与 DFPlayer 通信。tf_card_status_valid=false 表示 TF 卡信息尚未成功读取。用户询问 TF 卡播放器、硬件 MP3 或独立扬声器状态时必须调用本工具；不能用 self.music.status 或设备总音量代替。",
        PropertyList(),
        [](const PropertyList&) -> ToolResult {
            return ParseLocalPlayerResult(DFPlayerController::GetInstance().Status());
        });
}
