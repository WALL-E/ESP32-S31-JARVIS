#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Small PCM helpers shared by the audio capture path and the U-disk music
 * player: rate conversion, channel down-mixing and sample format reduction.
 * All functions are pure (no locks, no allocation) and work on signed 16-bit
 * little-endian PCM unless stated otherwise. */

typedef struct {
    uint32_t src_rate;
    uint32_t dst_rate;
    double step;
    double pos;
    int16_t prev;
    bool has_prev;
} resampler_t;

/* Initialises a streaming linear-interpolation resampler. */
void resampler_init(resampler_t *r, uint32_t src_rate, uint32_t dst_rate);

/* Resamples one chunk; state (position + last sample) carries over between
 * calls so there are no clicks at chunk boundaries. Returns output samples. */
int resampler_process(resampler_t *r, const int16_t *in, int n, int16_t *out, int out_cap);

/* Interleaved 16-bit PCM -> mono 16-bit (average of channels). */
int pcm_downmix_to_mono(const int16_t *src, int frames, int channels, int16_t *dst);

/* Interleaved packed 24-bit little-endian PCM -> mono 16-bit (top 16 bits). */
int pcm_downmix24_to_mono(const uint8_t *src, int frames, int channels, int16_t *dst);

/* 24 kHz -> 16 kHz decimation: every three input samples produce two output
 * samples (out_count is the number of 16 kHz samples to produce). */
void pcm_downsample_24k_to_16k(const int16_t *in, int16_t *out, int out_count);
