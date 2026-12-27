#include "pcm_utils.h"

#include <math.h>
#include <string.h>

void resampler_init(resampler_t *r, uint32_t src_rate, uint32_t dst_rate)
{
    r->src_rate = src_rate;
    r->dst_rate = dst_rate;
    r->step = (double)src_rate / (double)dst_rate;
    r->pos = 0.0;
    r->prev = 0;
    r->has_prev = false;
}

int resampler_process(resampler_t *r, const int16_t *in, int n, int16_t *out, int out_cap)
{
    if (n <= 0 || out_cap <= 0) {
        return 0;
    }
    if (r->src_rate == r->dst_rate) {
        int m = n < out_cap ? n : out_cap;
        memcpy(out, in, (size_t)m * sizeof(int16_t));
        return m;
    }

    int o = 0;
    double p = r->pos;
    while (o < out_cap && p < (double)n) {
        int i0 = (int)floor(p);
        double frac = p - (double)i0;
        int16_t a;
        int16_t b;
        if (i0 < 0) {
            if (!r->has_prev) {
                p += r->step;
                continue;
            }
            a = r->prev;
            b = in[0];
        } else if (i0 >= n - 1) {
            /* Needs the first sample of the next chunk; resume there. */
            break;
        } else {
            a = in[i0];
            b = in[i0 + 1];
        }
        out[o++] = (int16_t)(a + (int32_t)((double)(b - a) * frac));
        p += r->step;
    }
    r->pos = p - (double)n;
    r->prev = in[n - 1];
    r->has_prev = true;
    return o;
}

int pcm_downmix_to_mono(const int16_t *src, int frames, int channels, int16_t *dst)
{
    if (channels <= 1) {
        memcpy(dst, src, (size_t)frames * sizeof(int16_t));
        return frames;
    }
    for (int i = 0; i < frames; ++i) {
        int sum = 0;
        for (int c = 0; c < channels; ++c) {
            sum += src[i * channels + c];
        }
        dst[i] = (int16_t)(sum / channels);
    }
    return frames;
}

int pcm_downmix24_to_mono(const uint8_t *src, int frames, int channels, int16_t *dst)
{
    for (int i = 0; i < frames; ++i) {
        int sum = 0;
        for (int c = 0; c < channels; ++c) {
            const uint8_t *p = src + ((size_t)i * channels + c) * 3;
            int32_t v = (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16));
            if (v & 0x800000) {
                v |= ~0xFFFFFF;
            }
            sum += v >> 8;
        }
        int32_t mono = sum / channels;
        if (mono > 32767) {
            mono = 32767;
        } else if (mono < -32768) {
            mono = -32768;
        }
        dst[i] = (int16_t)mono;
    }
    return frames;
}

void pcm_downsample_24k_to_16k(const int16_t *in, int16_t *out, int out_count)
{
    for (int i = 0, k = 0; i < out_count / 2; ++i, k += 3) {
        out[2 * i] = in[k];
        out[2 * i + 1] = (int16_t)(((int32_t)in[k + 1] + (int32_t)in[k + 2]) / 2);
    }
}
