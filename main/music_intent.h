#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "music_player.h"

/* Maps a cloud STT transcript to a local music intent (play/pause/next/...)
 * so common voice commands can be handled without waiting for the LLM.
 * Returns MUSIC_INTENT_NONE when the text should go to the cloud instead. */
music_intent_t music_intent_parse(const char *text, char *song_out, size_t song_size);
