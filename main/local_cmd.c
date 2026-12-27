#include "local_cmd.h"

#include <stdlib.h>
#include <string.h>

#include "app_util.h"
#include "audio.h"
#include "music_intent.h"

static const char *const k_vol_up[] = {
    "大点声", "大声点", "声音大一点", "声音大点", "音量调大", "调大音量", "音量增大", "音量大点", "调高音量", "声音调大",
};
static const char *const k_vol_down[] = {
    "小点声", "小声点", "声音小一点", "声音小点", "音量调小", "调小音量", "音量减小", "音量小点", "调低音量", "声音调小",
};
static const char *const k_vol_mute[] = {"静音", "关闭声音", "音量最小", "音量调到最小"};
static const char *const k_vol_max[] = {"最大音量", "音量最大", "音量调到最大"};

#define VOLUME_STEP 10
#define VOLUME_MIN  0
#define VOLUME_MAX  100

/* Matches speaker volume phrases such as "大点声", "静音" or "音量 60". */
static bool parse_volume_command(const char *text, local_cmd_kind_t *kind, int *value)
{
    if (str_contains_any(text, k_vol_max, ARRAY_LEN(k_vol_max))) {
        *kind = LOCAL_CMD_VOL_SET;
        *value = VOLUME_MAX;
        return true;
    }
    if (str_contains_any(text, k_vol_mute, ARRAY_LEN(k_vol_mute))) {
        *kind = LOCAL_CMD_VOL_SET;
        *value = VOLUME_MIN;
        return true;
    }
    const char *p = strstr(text, "音量");
    if (p != NULL) {
        const char *q = p;
        while (*q != '\0' && (*q < '0' || *q > '9')) {
            q++;
        }
        if (*q >= '0' && *q <= '9') {
            int v = atoi(q);
            if (v >= VOLUME_MIN && v <= VOLUME_MAX) {
                *kind = LOCAL_CMD_VOL_SET;
                *value = v;
                return true;
            }
        }
    }
    if (str_contains_any(text, k_vol_up, ARRAY_LEN(k_vol_up))) {
        *kind = LOCAL_CMD_VOL_UP;
        return true;
    }
    if (str_contains_any(text, k_vol_down, ARRAY_LEN(k_vol_down))) {
        *kind = LOCAL_CMD_VOL_DOWN;
        return true;
    }
    return false;
}

static local_cmd_kind_t intent_to_local_cmd(music_intent_t intent)
{
    switch (intent) {
    case MUSIC_INTENT_PLAY: return LOCAL_CMD_MUSIC_PLAY;
    case MUSIC_INTENT_PLAY_SONG: return LOCAL_CMD_MUSIC_PLAY_SONG;
    case MUSIC_INTENT_PAUSE: return LOCAL_CMD_MUSIC_PAUSE;
    case MUSIC_INTENT_RESUME: return LOCAL_CMD_MUSIC_RESUME;
    case MUSIC_INTENT_STOP: return LOCAL_CMD_MUSIC_STOP;
    case MUSIC_INTENT_NEXT: return LOCAL_CMD_MUSIC_NEXT;
    case MUSIC_INTENT_PREV: return LOCAL_CMD_MUSIC_PREV;
    case MUSIC_INTENT_NONE:
    default: return LOCAL_CMD_NONE;
    }
}

bool local_cmd_parse(const char *text, local_cmd_t *out)
{
    if (text == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));

    char name[MUSIC_TRACK_NAME_MAX] = {0};
    music_intent_t intent = music_intent_parse(text, name, sizeof(name));
    out->kind = intent_to_local_cmd(intent);
    if (out->kind != LOCAL_CMD_NONE) {
        strlcpy(out->name, name, sizeof(out->name));
        return true;
    }

    if (!parse_volume_command(text, &out->kind, &out->value)) {
        out->kind = LOCAL_CMD_NONE;
        return false;
    }
    return true;
}

bool local_cmd_execute(const local_cmd_t *cmd)
{
    if (cmd == NULL) {
        return false;
    }
    switch (cmd->kind) {
    case LOCAL_CMD_MUSIC_PLAY:
        return music_player_execute_intent(MUSIC_INTENT_PLAY, NULL);
    case LOCAL_CMD_MUSIC_PLAY_SONG:
        return music_player_execute_intent(MUSIC_INTENT_PLAY_SONG, cmd->name);
    case LOCAL_CMD_MUSIC_PAUSE:
        return music_player_execute_intent(MUSIC_INTENT_PAUSE, NULL);
    case LOCAL_CMD_MUSIC_RESUME:
        return music_player_execute_intent(MUSIC_INTENT_RESUME, NULL);
    case LOCAL_CMD_MUSIC_STOP:
        return music_player_execute_intent(MUSIC_INTENT_STOP, NULL);
    case LOCAL_CMD_MUSIC_NEXT:
        return music_player_execute_intent(MUSIC_INTENT_NEXT, NULL);
    case LOCAL_CMD_MUSIC_PREV:
        return music_player_execute_intent(MUSIC_INTENT_PREV, NULL);
    case LOCAL_CMD_VOL_UP:
        audio_set_volume(clamp_int(audio_get_volume() + VOLUME_STEP, VOLUME_MIN, VOLUME_MAX));
        return true;
    case LOCAL_CMD_VOL_DOWN:
        audio_set_volume(clamp_int(audio_get_volume() - VOLUME_STEP, VOLUME_MIN, VOLUME_MAX));
        return true;
    case LOCAL_CMD_VOL_SET:
        audio_set_volume(clamp_int(cmd->value, VOLUME_MIN, VOLUME_MAX));
        return true;
    case LOCAL_CMD_NONE:
    default:
        return false;
    }
}

const char *local_cmd_name(local_cmd_kind_t kind)
{
    switch (kind) {
    case LOCAL_CMD_MUSIC_PLAY: return "music.play";
    case LOCAL_CMD_MUSIC_PLAY_SONG: return "music.play_song";
    case LOCAL_CMD_MUSIC_PAUSE: return "music.pause";
    case LOCAL_CMD_MUSIC_RESUME: return "music.resume";
    case LOCAL_CMD_MUSIC_STOP: return "music.stop";
    case LOCAL_CMD_MUSIC_NEXT: return "music.next";
    case LOCAL_CMD_MUSIC_PREV: return "music.prev";
    case LOCAL_CMD_VOL_UP: return "vol.up";
    case LOCAL_CMD_VOL_DOWN: return "vol.down";
    case LOCAL_CMD_VOL_SET: return "vol.set";
    case LOCAL_CMD_NONE:
    default: return "none";
    }
}
