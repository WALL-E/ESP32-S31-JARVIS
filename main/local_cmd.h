#pragma once

#include <stdbool.h>

#include "music_player.h"

/* Local voice commands intercepted from the cloud STT transcript. They are
 * executed on the device so common music/volume requests feel instant and do
 * not depend on the LLM. */

typedef enum {
    LOCAL_CMD_NONE = 0,
    LOCAL_CMD_MUSIC_PLAY,
    LOCAL_CMD_MUSIC_PLAY_SONG,
    LOCAL_CMD_MUSIC_PAUSE,
    LOCAL_CMD_MUSIC_RESUME,
    LOCAL_CMD_MUSIC_STOP,
    LOCAL_CMD_MUSIC_NEXT,
    LOCAL_CMD_MUSIC_PREV,
    LOCAL_CMD_VOL_UP,
    LOCAL_CMD_VOL_DOWN,
    LOCAL_CMD_VOL_SET,
} local_cmd_kind_t;

typedef struct {
    local_cmd_kind_t kind;
    int value;                        /* volume for LOCAL_CMD_VOL_SET */
    char name[MUSIC_TRACK_NAME_MAX];  /* song query for LOCAL_CMD_MUSIC_PLAY_SONG */
} local_cmd_t;

/* Parses a transcript into a local command. Returns false when the text
 * should be handled by the cloud LLM. On success out->kind != LOCAL_CMD_NONE. */
bool local_cmd_parse(const char *text, local_cmd_t *out);

/* Executes a parsed command (music playback or speaker volume). */
bool local_cmd_execute(const local_cmd_t *cmd);

/* Stable short name used in logs. */
const char *local_cmd_name(local_cmd_kind_t kind);
