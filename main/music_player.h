#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Local music player: scans a FAT32 U disk mounted at /usb for MP3/WAV/FLAC
 * files and plays them through the ES8311 speaker at 24 kHz mono. Cloud TTS
 * has priority over local music (the assistant pauses music during a voice
 * turn and resumes it when the conversation goes idle). */

#define MUSIC_MAX_TRACKS     128
#define MUSIC_TRACK_NAME_MAX 96
#define MUSIC_TRACK_PATH_MAX 280

typedef enum {
    MUSIC_STATE_IDLE = 0,
    MUSIC_STATE_PLAYING,
    MUSIC_STATE_PAUSED,
} music_state_t;

typedef enum {
    MUSIC_INTENT_NONE = 0,
    MUSIC_INTENT_PLAY,
    MUSIC_INTENT_PLAY_SONG,
    MUSIC_INTENT_PAUSE,
    MUSIC_INTENT_RESUME,
    MUSIC_INTENT_STOP,
    MUSIC_INTENT_NEXT,
    MUSIC_INTENT_PREV,
} music_intent_t;

typedef struct {
    bool mounted;                             /* U disk mounted */
    int track_count;                          /* songs in playlist */
    int current_index;                        /* -1 if no current track */
    char current_name[MUSIC_TRACK_NAME_MAX];  /* current song name */
    music_state_t state;
    bool paused_by_voice;                     /* paused automatically by a voice turn */
    uint32_t position_ms;
    uint32_t duration_ms;                     /* 0 if unknown/estimated unavailable */
    uint32_t source_rate;                     /* decoded source sample rate */
    uint8_t source_channels;
    int volume;                               /* speaker volume 0..100 */
} music_status_t;

/* Creates the player task, registers the USB mount callback and allocates the
 * playlist. Call after audio_init() and before usb_storage_init(). */
void music_player_init(void);

bool music_player_is_mounted(void);
bool music_player_has_tracks(void);

/* Transport controls (return true when accepted). */
bool music_player_play(void);                 /* resume if paused, else (re)start current/first */
bool music_player_play_index(int index);
bool music_player_pause(void);
bool music_player_resume(void);
bool music_player_stop(void);
bool music_player_next(void);
bool music_player_prev(void);
bool music_player_toggle(void);

/* Finds a track by (partial) song name; returns index or -1. */
int music_player_find(const char *query);
bool music_player_play_song(const char *query);

/* Snapshot for the web UI / MCP status. */
void music_player_get_status(music_status_t *out);

/* Formats the playlist into buf as "1. name; 2. name; ..." (returns count). */
int music_player_format_list(char *buf, size_t buf_size, int max_items);

/* Voice turn arbitration: pause when the wake word / BOOT button starts a
 * turn, resume automatically once the conversation is idle again. */
void music_player_pause_for_voice(void);
void music_player_resume_after_voice(void);
bool music_player_paused_by_voice(void);

/* STT keyword interception (fast local commands without the cloud LLM). */
music_intent_t music_player_parse_stt(const char *text, char *name_out, size_t name_size);
bool music_player_execute_intent(music_intent_t intent, const char *name);
