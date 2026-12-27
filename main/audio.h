#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum {
    AUDIO_STATE_IDLE = 0,
    AUDIO_STATE_LISTENING,
    AUDIO_STATE_SPEAKING,
    AUDIO_STATE_PLAYING_MUSIC,
} audio_state_t;

typedef void (*audio_uplink_cb_t)(const uint8_t *opus, size_t len);
typedef void (*audio_wake_cb_t)(void);

/* Initializes I2C/I2S, the ES8311 codec, the Opus encoder/decoder, the wake
 * word model and the audio tasks. */
esp_err_t audio_init(void);

/* Always-on wake word detection ("Jarvis"). While armed, the microphone is
 * captured continuously at 24 kHz, decimated to 16 kHz and fed to WakeNet.
 * cb is invoked from the capture task; it must return quickly. */
esp_err_t audio_wake_word_start(audio_wake_cb_t cb);
void audio_wake_word_stop(void);
bool audio_wake_word_available(void);

/* Push-to-talk / continuous listening microphone path. Each encoded Opus frame
 * is delivered on the audio task. */
esp_err_t audio_start_listening(audio_uplink_cb_t cb);
void audio_stop_listening(void);

/* Energy-based voice activity of the current uplink (valid while listening). */
bool audio_vad_speech_active(void);

/* Downlink TTS path. begin -> push(1..N) -> finish, then wait for drained. */
void audio_playback_begin(void);
bool audio_playback_push(const uint8_t *opus, size_t len);
void audio_playback_finish(void);
bool audio_playback_drained(void);
void audio_playback_abort(void);

/* Local (U disk music) playback path. Shares the 24 kHz mono speaker output
 * with cloud TTS; cloud TTS has priority and preempts local audio. */
bool audio_music_begin(void);
bool audio_music_write(const int16_t *pcm, size_t samples);
void audio_music_end(void);

/* Speaker volume 0..100 (persists across codec open/close). */
void audio_set_volume(int volume);
int audio_get_volume(void);

/* Stops all codec activity and disables the speaker amplifier. */
void audio_shutdown(void);

audio_state_t audio_get_state(void);
