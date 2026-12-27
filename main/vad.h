#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Lightweight energy-based voice activity detector for the uplink audio path.
 * It drives the "did the user say anything" logic for follow-up timeouts; it
 * is intentionally simple and stateful instead of a neural VAD. */

typedef struct {
    bool speech;
    uint32_t noise_rms;
    int above;
    int below;
} vad_t;

/* Resets the detector to the idle state (no speech, default noise floor). */
void vad_reset(vad_t *vad);

/* Feeds one chunk of 16 kHz mono PCM and returns the current speech flag. */
bool vad_process(vad_t *vad, const int16_t *pcm, int samples);
