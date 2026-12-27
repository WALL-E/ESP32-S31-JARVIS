#include "mcp_server.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "music_player.h"

static const char *TAG = "mcp";

#define MCP_PROTOCOL_VERSION "2024-11-05"

static const char *state_name(music_state_t st)
{
    switch (st) {
    case MUSIC_STATE_PLAYING: return "playing";
    case MUSIC_STATE_PAUSED: return "paused";
    default: return "idle";
    }
}

static void format_time(uint32_t ms, char *buf, size_t size)
{
    unsigned total = ms / 1000;
    snprintf(buf, size, "%u:%02u", total / 60, total % 60);
}

/* ------------------------------------------------------------------------- */
/* JSON helpers                                                              */
/* ------------------------------------------------------------------------- */

static cJSON *make_text_result(const cJSON *id, const char *text, bool is_error)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddItemToObject(root, "id", cJSON_Duplicate(id, 1));
    cJSON *result = cJSON_AddObjectToObject(root, "result");
    cJSON *content = cJSON_AddArrayToObject(result, "content");
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", text != NULL ? text : "");
    cJSON_AddItemToArray(content, item);
    cJSON_AddBoolToObject(result, "isError", is_error);
    return root;
}

static cJSON *make_error(const cJSON *id, int code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddItemToObject(root, "id", cJSON_Duplicate(id, 1));
    cJSON *err = cJSON_AddObjectToObject(root, "error");
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", message);
    return root;
}

static void add_tool(cJSON *tools, const char *name, const char *desc, cJSON *props, const char *required)
{
    cJSON *tool = cJSON_CreateObject();
    cJSON_AddStringToObject(tool, "name", name);
    cJSON_AddStringToObject(tool, "description", desc);
    cJSON *schema = cJSON_AddObjectToObject(tool, "inputSchema");
    cJSON_AddStringToObject(schema, "type", "object");
    if (props != NULL) {
        cJSON_AddItemToObject(schema, "properties", props);
    } else {
        cJSON_AddObjectToObject(schema, "properties");
    }
    if (required != NULL && required[0] != '\0') {
        cJSON *req = cJSON_AddArrayToObject(schema, "required");
        cJSON_AddItemToArray(req, cJSON_CreateString(required));
    }
    cJSON_AddItemToArray(tools, tool);
}

static cJSON *build_tools(void)
{
    cJSON *tools = cJSON_CreateArray();

    cJSON *name_prop = cJSON_CreateObject();
    cJSON *name_schema = cJSON_AddObjectToObject(name_prop, "name");
    cJSON_AddStringToObject(name_schema, "type", "string");
    cJSON_AddStringToObject(name_schema, "description", "歌曲名或歌名关键词（中文，可省略“的”等字）");
    add_tool(tools, "self.music.play",
             "播放 U 盘里的音乐。不带参数时继续/开始播放；带 name 时播放匹配的歌曲。",
             name_prop, NULL);

    cJSON *song_prop = cJSON_CreateObject();
    cJSON *song_schema = cJSON_AddObjectToObject(song_prop, "name");
    cJSON_AddStringToObject(song_schema, "type", "string");
    cJSON_AddStringToObject(song_schema, "description", "要播放的歌曲名或关键词");
    add_tool(tools, "self.music.play_song",
             "按歌名在 U 盘音乐库里查找并播放一首歌。",
             song_prop, "name");

    add_tool(tools, "self.music.pause", "暂停当前正在播放的 U 盘音乐。", NULL, NULL);
    add_tool(tools, "self.music.resume", "继续播放暂停中的 U 盘音乐。", NULL, NULL);
    add_tool(tools, "self.music.stop", "停止播放 U 盘音乐。", NULL, NULL);
    add_tool(tools, "self.music.next", "切换到下一首 U 盘歌曲。", NULL, NULL);
    add_tool(tools, "self.music.prev", "切换到上一首 U 盘歌曲。", NULL, NULL);
    add_tool(tools, "self.music.list", "列出 U 盘音乐库里可播放的歌曲名称列表。", NULL, NULL);
    add_tool(tools, "self.music.status", "查询当前音乐播放状态（曲目、进度、音量）。", NULL, NULL);

    cJSON *vol_prop = cJSON_CreateObject();
    cJSON *vol_schema = cJSON_AddObjectToObject(vol_prop, "volume");
    cJSON_AddStringToObject(vol_schema, "type", "integer");
    cJSON_AddStringToObject(vol_schema, "description", "扬声器音量，0 到 100");
    cJSON_AddNumberToObject(vol_schema, "minimum", 0);
    cJSON_AddNumberToObject(vol_schema, "maximum", 100);
    add_tool(tools, "self.audio.set_volume",
             "设置扬声器音量（0-100），影响语音回答和 U 盘音乐。",
             vol_prop, "volume");

    return tools;
}

/* ------------------------------------------------------------------------- */
/* Tool execution                                                            */
/* ------------------------------------------------------------------------- */

static void describe_now_playing(char *buf, size_t size)
{
    music_status_t ms;
    music_player_get_status(&ms);
    if (ms.current_index >= 0 && ms.current_name[0] != '\0') {
        snprintf(buf, size, "%s《%s》", ms.state == MUSIC_STATE_PLAYING ? "正在播放" : "已暂停", ms.current_name);
    } else {
        snprintf(buf, size, "当前没有正在播放的音乐");
    }
}

static bool execute_tool(const char *name, const cJSON *args, char *reply, size_t reply_size, bool *is_error)
{
    *is_error = false;

    if (strcmp(name, "self.music.play") == 0) {
        const char *query = NULL;
        cJSON *n = cJSON_IsObject(args) ? cJSON_GetObjectItem(args, "name") : NULL;
        if (cJSON_IsString(n) && n->valuestring[0] != '\0') {
            query = n->valuestring;
        }
        if (query != NULL) {
            if (!music_player_is_mounted() || !music_player_has_tracks()) {
                snprintf(reply, reply_size, "U 盘未挂载或里面没有 MP3/WAV/FLAC 音乐文件");
                return true;
            }
            if (music_player_play_song(query)) {
                char now[160];
                describe_now_playing(now, sizeof(now));
                snprintf(reply, reply_size, "%s", now);
            } else {
                snprintf(reply, reply_size, "U 盘里没有找到包含“%s”的歌曲", query);
            }
            return true;
        }
        if (!music_player_is_mounted() || !music_player_has_tracks()) {
            snprintf(reply, reply_size, "U 盘未挂载或里面没有 MP3/WAV/FLAC 音乐文件");
            return true;
        }
        if (music_player_play()) {
            char now[160];
            describe_now_playing(now, sizeof(now));
            snprintf(reply, reply_size, "%s", now);
        } else {
            snprintf(reply, reply_size, "无法开始播放");
        }
        return true;
    }

    if (strcmp(name, "self.music.play_song") == 0) {
        cJSON *n = cJSON_IsObject(args) ? cJSON_GetObjectItem(args, "name") : NULL;
        if (!cJSON_IsString(n) || n->valuestring[0] == '\0') {
            return false;
        }
        if (!music_player_is_mounted() || !music_player_has_tracks()) {
            snprintf(reply, reply_size, "U 盘未挂载或里面没有 MP3/WAV/FLAC 音乐文件");
            return true;
        }
        if (music_player_play_song(n->valuestring)) {
            char now[160];
            describe_now_playing(now, sizeof(now));
            snprintf(reply, reply_size, "%s", now);
        } else {
            snprintf(reply, reply_size, "U 盘里没有找到包含“%s”的歌曲", n->valuestring);
        }
        return true;
    }

    if (strcmp(name, "self.music.pause") == 0) {
        if (music_player_pause()) {
            snprintf(reply, reply_size, "已暂停播放");
        } else {
            snprintf(reply, reply_size, "当前没有正在播放的音乐");
        }
        return true;
    }

    if (strcmp(name, "self.music.resume") == 0) {
        if (music_player_resume()) {
            char now[160];
            describe_now_playing(now, sizeof(now));
            snprintf(reply, reply_size, "已继续播放，%s", now);
        } else {
            snprintf(reply, reply_size, "当前没有可以继续的歌曲，请先说歌名或让我播放音乐");
        }
        return true;
    }

    if (strcmp(name, "self.music.stop") == 0) {
        music_player_stop();
        snprintf(reply, reply_size, "已停止播放");
        return true;
    }

    if (strcmp(name, "self.music.next") == 0) {
        if (!music_player_has_tracks()) {
            snprintf(reply, reply_size, "U 盘未挂载或没有歌曲");
            return true;
        }
        if (music_player_next()) {
            char now[160];
            describe_now_playing(now, sizeof(now));
            snprintf(reply, reply_size, "已切换到下一首，%s", now);
        } else {
            snprintf(reply, reply_size, "切换歌曲失败");
        }
        return true;
    }

    if (strcmp(name, "self.music.prev") == 0) {
        if (!music_player_has_tracks()) {
            snprintf(reply, reply_size, "U 盘未挂载或没有歌曲");
            return true;
        }
        if (music_player_prev()) {
            char now[160];
            describe_now_playing(now, sizeof(now));
            snprintf(reply, reply_size, "已切换到上一首，%s", now);
        } else {
            snprintf(reply, reply_size, "切换歌曲失败");
        }
        return true;
    }

    if (strcmp(name, "self.music.list") == 0) {
        if (!music_player_is_mounted()) {
            snprintf(reply, reply_size, "没有检测到 U 盘，请把 FAT32 格式的 U 盘插入 USB Host 接口");
            return true;
        }
        music_status_t ms;
        music_player_get_status(&ms);
        if (ms.track_count <= 0) {
            snprintf(reply, reply_size, "U 盘里没有找到 MP3/WAV/FLAC 音乐文件");
            return true;
        }
        char list[1536];
        int shown = music_player_format_list(list, sizeof(list), 40);
        if (ms.track_count > shown) {
            snprintf(reply, reply_size, "U 盘共 %d 首歌曲，前 %d 首：%s；……", ms.track_count, shown, list);
        } else {
            snprintf(reply, reply_size, "U 盘共 %d 首歌曲：%s", ms.track_count, list);
        }
        return true;
    }

    if (strcmp(name, "self.music.status") == 0) {
        music_status_t ms;
        music_player_get_status(&ms);
        if (!ms.mounted) {
            snprintf(reply, reply_size, "未检测到 U 盘；音量 %d", ms.volume);
            return true;
        }
        char pos[16];
        char dur[16];
        format_time(ms.position_ms, pos, sizeof(pos));
        format_time(ms.duration_ms, dur, sizeof(dur));
        if (ms.current_index >= 0) {
            snprintf(reply, reply_size, "U 盘已挂载，共 %d 首；状态 %s，曲目《%s》，进度 %s/%s，音量 %d",
                     ms.track_count, state_name(ms.state), ms.current_name, pos, dur, ms.volume);
        } else {
            snprintf(reply, reply_size, "U 盘已挂载，共 %d 首；当前未播放，音量 %d", ms.track_count, ms.volume);
        }
        return true;
    }

    if (strcmp(name, "self.audio.set_volume") == 0) {
        cJSON *v = cJSON_IsObject(args) ? cJSON_GetObjectItem(args, "volume") : NULL;
        if (!cJSON_IsNumber(v)) {
            return false;
        }
        int vol = v->valueint;
        if (vol < 0) {
            vol = 0;
        }
        if (vol > 100) {
            vol = 100;
        }
        audio_set_volume(vol);
        snprintf(reply, reply_size, "音量已设置为 %d", vol);
        return true;
    }

    return false;
}

/* ------------------------------------------------------------------------- */
/* JSON-RPC dispatch                                                         */
/* ------------------------------------------------------------------------- */

char *mcp_server_handle(const cJSON *payload)
{
    if (!cJSON_IsObject(payload)) {
        return NULL;
    }
    cJSON *method = cJSON_GetObjectItem(payload, "method");
    if (!cJSON_IsString(method)) {
        return NULL;
    }
    const char *m = method->valuestring;
    cJSON *id = cJSON_GetObjectItem(payload, "id");

    if (strncmp(m, "notifications/", 14) == 0) {
        return NULL; /* notifications/initialized etc. need no reply */
    }
    if (id == NULL) {
        return NULL; /* JSON-RPC notification */
    }

    cJSON *resp = NULL;
    if (strcmp(m, "initialize") == 0) {
        resp = cJSON_CreateObject();
        cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
        cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, 1));
        cJSON *result = cJSON_AddObjectToObject(resp, "result");
        cJSON_AddStringToObject(result, "protocolVersion", MCP_PROTOCOL_VERSION);
        cJSON *caps = cJSON_AddObjectToObject(result, "capabilities");
        cJSON_AddObjectToObject(caps, "tools");
        const esp_app_desc_t *desc = esp_app_get_description();
        cJSON *info = cJSON_AddObjectToObject(result, "serverInfo");
        cJSON_AddStringToObject(info, "name", desc->project_name);
        cJSON_AddStringToObject(info, "version", desc->version);
    } else if (strcmp(m, "ping") == 0) {
        resp = cJSON_CreateObject();
        cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
        cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, 1));
        cJSON_AddObjectToObject(resp, "result");
    } else if (strcmp(m, "tools/list") == 0) {
        resp = cJSON_CreateObject();
        cJSON_AddStringToObject(resp, "jsonrpc", "2.0");
        cJSON_AddItemToObject(resp, "id", cJSON_Duplicate(id, 1));
        cJSON *result = cJSON_AddObjectToObject(resp, "result");
        cJSON_AddItemToObject(result, "tools", build_tools());
    } else if (strcmp(m, "tools/call") == 0) {
        cJSON *params = cJSON_GetObjectItem(payload, "params");
        cJSON *name = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "name") : NULL;
        cJSON *args = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "arguments") : NULL;
        if (!cJSON_IsString(name)) {
            resp = make_error(id, -32602, "Missing tool name");
        } else {
            char reply[2048];
            bool is_error = false;
            if (execute_tool(name->valuestring, args, reply, sizeof(reply), &is_error)) {
                resp = make_text_result(id, reply, is_error);
                ESP_LOGI(TAG, "Tool call %s -> %s", name->valuestring, reply);
            } else {
                char msg[160];
                snprintf(msg, sizeof(msg), "Invalid arguments or unknown tool: %s", name->valuestring);
                resp = make_error(id, -32602, msg);
                ESP_LOGW(TAG, "%s", msg);
            }
        }
    } else {
        char msg[128];
        snprintf(msg, sizeof(msg), "Method not implemented: %s", m);
        resp = make_error(id, -32601, msg);
    }

    if (resp == NULL) {
        return NULL;
    }
    char *text = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    return text;
}

void mcp_server_init(void)
{
    ESP_LOGI(TAG, "Device MCP server ready (music + volume tools)");
}
