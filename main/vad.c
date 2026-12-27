#include "vad.h"

#include <math.h>

#define VAD_DEFAULT_NOISE_RMS   180
#define VAD_MIN_THRESHOLD       600
#define VAD_NOISE_MULTIPLIER    4
#define VAD_ONSET_CHUNKS        2    /* ~60 ms above threshold starts speech */
#define VAD_HANGOVER_CHUNKS     14   /* ~420 ms below threshold ends speech */
#define VAD_COUNTER_LIMIT       100

void vad_reset(vad_t *vad)
{
    if (vad == NULL) {
        return;
    }
    vad->speech = false;
    vad->noise_rms = VAD_DEFAULT_NOISE_RMS;
    vad->above = 0;
    vad->below = 0;
}

bool vad_process(vad_t *vad, const int16_t *pcm, int samples)
{
    if (vad == NULL || pcm == NULL || samples <= 0) {
        return false;
    }

    uint64_t sum = 0;
    for (int i = 0; i < samples; ++i) {
        int32_t v = pcm[i];
        sum += (uint32_t)(v * v);
    }
    uint32_t rms = (uint32_t)sqrtf((float)sum / (float)samples);
    uint32_t threshold = vad->noise_rms * VAD_NOISE_MULTIPLIER;
    if (threshold < VAD_MIN_THRESHOLD) {
        threshold = VAD_MIN_THRESHOLD;
    }

    if (rms > threshold) {
        if (vad->above < VAD_COUNTER_LIMIT) {
            vad->above++;
        }
        vad->below = 0;
        if (!vad->speech && vad->above >= VAD_ONSET_CHUNKS) {
            vad->speech = true;
        }
    } else {
        if (vad->below < VAD_COUNTER_LIMIT) {
            vad->below++;
        }
        vad->above = 0;
        if (vad->speech && vad->below >= VAD_HANGOVER_CHUNKS) {
            vad->speech = false;
        }
        if (!vad->speech) {
            /* Slow moving average of the background noise floor. */
            vad->noise_rms = (vad->noise_rms * 15 + rms) >> 4;
        }
    }
    return vad->speech;
}
