#include "mcp_server.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "app_util.h"
#include "audio.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "music_player.h"

static const char *TAG = "mcp";

#define MCP_PROTOCOL_VERSION "2024-11-05"
#define MCP_REPLY_MAX 2048
#define MCP_NOW_PLAYING_MAX 160
#define MCP_LIST_MAX 1536
#define MCP_LIST_LIMIT 40
#define MCP_VOLUME_MIN 0
#define MCP_VOLUME_MAX 100

/* ------------------------------------------------------------------------- */
/* Formatting helpers                                                        */
/* ------------------------------------------------------------------------- */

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

static void format_now_playing(char *buf, size_t size)
{
    music_status_t ms;
    music_player_get_status(&ms);
    if (ms.current_index >= 0 && ms.current_name[0] != '\0') {
        snprintf(buf, size, "%s《%s》", ms.state == MUSIC_STATE_PLAYING ? "正在播放" : "已暂停", ms.current_name);
    } else {
        snprintf(buf, size, "当前没有正在播放的音乐");
    }
}

static void reply_now_playing(char *reply, size_t reply_size, const char *prefix)
{
    char now[MCP_NOW_PLAYING_MAX];
    format_now_playing(now, sizeof(now));
    if (prefix != NULL) {
        snprintf(reply, reply_size, "%s%s", prefix, now);
    } else {
        snprintf(reply, reply_size, "%s", now);
    }
}

static bool music_playable(void)
{
    return music_player_is_mounted() && music_player_has_tracks();
}

static const cJSON *get_arg(const cJSON *args, const char *key)
{
    return cJSON_IsObject(args) ? cJSON_GetObjectItem(args, key) : NULL;
}

/* Returns the argument string only when it is a non-empty string, else NULL. */
static const char *get_string_arg(const cJSON *args, const char *key)
{
    const cJSON *item = get_arg(args, key);
    return (cJSON_IsString(item) && item->valuestring[0] != '\0') ? item->valuestring : NULL;
}

/* ------------------------------------------------------------------------- */
/* JSON helpers                                                              */
/* ------------------------------------------------------------------------- */

static cJSON *make_response(const cJSON *id)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "jsonrpc", "2.0");
    cJSON_AddItemToObject(root, "id", cJSON_Duplicate(id, 1));
    return root;
}

static cJSON *make_text_result(const cJSON *id, const char *text, bool is_error)
{
    cJSON *root = make_response(id);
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
    cJSON *root = make_response(id);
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

static cJSON *string_prop(const char *name, const char *desc)
{
    cJSON *props = cJSON_CreateObject();
    cJSON *prop = cJSON_AddObjectToObject(props, name);
    cJSON_AddStringToObject(prop, "type", "string");
    cJSON_AddStringToObject(prop, "description", desc);
    return props;
}

static cJSON *build_tools(void)
{
    cJSON *tools = cJSON_CreateArray();

    add_tool(tools, "self.music.play",
             "播放 U 盘里的音乐。不带参数时继续/开始播放；带 name 时播放匹配的歌曲。",
             string_prop("name", "歌曲名或歌名关键词（中文，可省略“的”等字）"), NULL);

    add_tool(tools, "self.music.play_song",
             "按歌名在 U 盘音乐库里查找并播放一首歌。",
             string_prop("name", "要播放的歌曲名或关键词"), "name");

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
    cJSON_AddNumberToObject(vol_schema, "minimum", MCP_VOLUME_MIN);
    cJSON_AddNumberToObject(vol_schema, "maximum", MCP_VOLUME_MAX);
    add_tool(tools, "self.audio.set_volume",
             "设置扬声器音量（0-100），影响语音回答和 U 盘音乐。",
             vol_prop, "volume");

    return tools;
}

/* ------------------------------------------------------------------------- */
/* Tool handlers                                                             */
/* Each handler returns true when it produced a reply, false when arguments  */
/* are invalid (mapped to a JSON-RPC -32602 error).                          */
/* ------------------------------------------------------------------------- */

static bool tool_music_play(const cJSON *args, char *reply, size_t reply_size)
{
    if (!music_playable()) {
        snprintf(reply, reply_size, "U 盘未挂载或里面没有 MP3/WAV/FLAC 音乐文件");
        return true;
    }
    const char *query = get_string_arg(args, "name");
    if (query != NULL) {
        if (music_player_play_song(query)) {
            reply_now_playing(reply, reply_size, NULL);
        } else {
            snprintf(reply, reply_size, "U 盘里没有找到包含“%s”的歌曲", query);
        }
        return true;
    }
    if (music_player_play()) {
        reply_now_playing(reply, reply_size, NULL);
    } else {
        snprintf(reply, reply_size, "无法开始播放");
    }
    return true;
}

static bool tool_music_play_song(const cJSON *args, char *reply, size_t reply_size)
{
    const char *name = get_string_arg(args, "name");
    if (name == NULL) {
        return false;
    }
    if (!music_playable()) {
        snprintf(reply, reply_size, "U 盘未挂载或里面没有 MP3/WAV/FLAC 音乐文件");
        return true;
    }
    if (music_player_play_song(name)) {
        reply_now_playing(reply, reply_size, NULL);
    } else {
        snprintf(reply, reply_size, "U 盘里没有找到包含“%s”的歌曲", name);
    }
    return true;
}

static bool tool_music_pause(const cJSON *args, char *reply, size_t reply_size)
{
    (void)args;
    snprintf(reply, reply_size, "%s", music_player_pause() ? "已暂停播放" : "当前没有正在播放的音乐");
    return true;
}

static bool tool_music_resume(const cJSON *args, char *reply, size_t reply_size)
{
    (void)args;
    if (music_player_resume()) {
        reply_now_playing(reply, reply_size, "已继续播放，");
    } else {
        snprintf(reply, reply_size, "当前没有可以继续的歌曲，请先说歌名或让我播放音乐");
    }
    return true;
}

static bool tool_music_stop(const cJSON *args, char *reply, size_t reply_size)
{
    (void)args;
    music_player_stop();
    snprintf(reply, reply_size, "已停止播放");
    return true;
}

static bool tool_music_skip(const cJSON *args, char *reply, size_t reply_size, bool next)
{
    (void)args;
    if (!music_player_has_tracks()) {
        snprintf(reply, reply_size, "U 盘未挂载或没有歌曲");
        return true;
    }
    bool ok = next ? music_player_next() : music_player_prev();
    if (ok) {
        reply_now_playing(reply, reply_size, next ? "已切换到下一首，" : "已切换到上一首，");
    } else {
        snprintf(reply, reply_size, "切换歌曲失败");
    }
    return true;
}

static bool tool_music_next(const cJSON *args, char *reply, size_t reply_size)
{
    return tool_music_skip(args, reply, reply_size, true);
}

static bool tool_music_prev(const cJSON *args, char *reply, size_t reply_size)
{
    return tool_music_skip(args, reply, reply_size, false);
}

static bool tool_music_list(const cJSON *args, char *reply, size_t reply_size)
{
    (void)args;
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
    char list[MCP_LIST_MAX];
    int shown = music_player_format_list(list, sizeof(list), MCP_LIST_LIMIT);
    if (ms.track_count > shown) {
        snprintf(reply, reply_size, "U 盘共 %d 首歌曲，前 %d 首：%s；……", ms.track_count, shown, list);
    } else {
        snprintf(reply, reply_size, "U 盘共 %d 首歌曲：%s", ms.track_count, list);
    }
    return true;
}

static bool tool_music_status(const cJSON *args, char *reply, size_t reply_size)
{
    (void)args;
    music_status_t ms;
    music_player_get_status(&ms);
    if (!ms.mounted) {
        snprintf(reply, reply_size, "未检测到 U 盘；音量 %d", ms.volume);
        return true;
    }
    if (ms.current_index >= 0) {
        char pos[16];
        char dur[16];
        format_time(ms.position_ms, pos, sizeof(pos));
        format_time(ms.duration_ms, dur, sizeof(dur));
        snprintf(reply, reply_size, "U 盘已挂载，共 %d 首；状态 %s，曲目《%s》，进度 %s/%s，音量 %d",
                 ms.track_count, state_name(ms.state), ms.current_name, pos, dur, ms.volume);
    } else {
        snprintf(reply, reply_size, "U 盘已挂载，共 %d 首；当前未播放，音量 %d", ms.track_count, ms.volume);
    }
    return true;
}

static bool tool_audio_set_volume(const cJSON *args, char *reply, size_t reply_size)
{
    const cJSON *v = get_arg(args, "volume");
    if (!cJSON_IsNumber(v)) {
        return false;
    }
    int vol = clamp_int(v->valueint, MCP_VOLUME_MIN, MCP_VOLUME_MAX);
    audio_set_volume(vol);
    snprintf(reply, reply_size, "音量已设置为 %d", vol);
    return true;
}

/* ------------------------------------------------------------------------- */
/* JSON-RPC dispatch                                                         */
/* ------------------------------------------------------------------------- */

typedef bool (*mcp_tool_fn_t)(const cJSON *args, char *reply, size_t reply_size);

typedef struct {
    const char *name;
    mcp_tool_fn_t run;
} mcp_tool_entry_t;

static const mcp_tool_entry_t s_tool_table[] = {
    {"self.music.play", tool_music_play},
    {"self.music.play_song", tool_music_play_song},
    {"self.music.pause", tool_music_pause},
    {"self.music.resume", tool_music_resume},
    {"self.music.stop", tool_music_stop},
    {"self.music.next", tool_music_next},
    {"self.music.prev", tool_music_prev},
    {"self.music.list", tool_music_list},
    {"self.music.status", tool_music_status},
    {"self.audio.set_volume", tool_audio_set_volume},
};

static const mcp_tool_entry_t *find_tool(const char *name)
{
    for (size_t i = 0; i < ARRAY_LEN(s_tool_table); ++i) {
        if (strcmp(s_tool_table[i].name, name) == 0) {
            return &s_tool_table[i];
        }
    }
    return NULL;
}

static cJSON *handle_initialize(const cJSON *id)
{
    cJSON *resp = make_response(id);
    cJSON *result = cJSON_AddObjectToObject(resp, "result");
    cJSON_AddStringToObject(result, "protocolVersion", MCP_PROTOCOL_VERSION);
    cJSON *caps = cJSON_AddObjectToObject(result, "capabilities");
    cJSON_AddObjectToObject(caps, "tools");
    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON *info = cJSON_AddObjectToObject(result, "serverInfo");
    cJSON_AddStringToObject(info, "name", desc->project_name);
    cJSON_AddStringToObject(info, "version", desc->version);
    return resp;
}

static cJSON *handle_ping(const cJSON *id)
{
    cJSON *resp = make_response(id);
    cJSON_AddObjectToObject(resp, "result");
    return resp;
}

static cJSON *handle_tools_list(const cJSON *id)
{
    cJSON *resp = make_response(id);
    cJSON *result = cJSON_AddObjectToObject(resp, "result");
    cJSON_AddItemToObject(result, "tools", build_tools());
    return resp;
}

static cJSON *handle_tools_call(const cJSON *id, const cJSON *payload)
{
    const cJSON *params = cJSON_GetObjectItem(payload, "params");
    const cJSON *name = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "name") : NULL;
    const cJSON *args = cJSON_IsObject(params) ? cJSON_GetObjectItem(params, "arguments") : NULL;
    if (!cJSON_IsString(name)) {
        return make_error(id, -32602, "Missing tool name");
    }

    char reply[MCP_REPLY_MAX];
    const mcp_tool_entry_t *tool = find_tool(name->valuestring);
    if (tool != NULL && tool->run(args, reply, sizeof(reply))) {
        ESP_LOGI(TAG, "Tool call %s -> %s", name->valuestring, reply);
        return make_text_result(id, reply, false);
    }

    char msg[160];
    snprintf(msg, sizeof(msg), "Invalid arguments or unknown tool: %s", name->valuestring);
    ESP_LOGW(TAG, "%s", msg);
    return make_error(id, -32602, msg);
}

char *mcp_server_handle(const cJSON *payload)
{
    if (!cJSON_IsObject(payload)) {
        return NULL;
    }
    const cJSON *method = cJSON_GetObjectItem(payload, "method");
    if (!cJSON_IsString(method)) {
        return NULL;
    }
    const char *m = method->valuestring;
    const cJSON *id = cJSON_GetObjectItem(payload, "id");

    if (strncmp(m, "notifications/", 14) == 0) {
        return NULL; /* notifications/initialized etc. need no reply */
    }
    if (id == NULL) {
        return NULL; /* JSON-RPC notification */
    }

    cJSON *resp = NULL;
    if (strcmp(m, "initialize") == 0) {
        resp = handle_initialize(id);
    } else if (strcmp(m, "ping") == 0) {
        resp = handle_ping(id);
    } else if (strcmp(m, "tools/list") == 0) {
        resp = handle_tools_list(id);
    } else if (strcmp(m, "tools/call") == 0) {
        resp = handle_tools_call(id, payload);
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
