#include "music_player.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "audio.h"
#include "board_config.h"
#include "esp_audio_dec_default.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb_storage.h"

static const char *TAG = "music";

#define IN_BUF_SIZE       4096
#define DEC_OUT_BUF_SIZE  131072
#define MONO_BUF_MAX      (DEC_OUT_BUF_SIZE / 2)   /* max mono samples per decoded chunk */
#define PCM_OUT_MAX       (MONO_BUF_MAX * 4)        /* generous room for up-sampling */
#define PLAYER_TASK_STACK 16384

/* ------------------------------------------------------------------------- */
/* State                                                                     */
/* ------------------------------------------------------------------------- */

static SemaphoreHandle_t s_mutex;
static SemaphoreHandle_t s_cmd_sem;
static TaskHandle_t s_task;

static char (*s_paths)[MUSIC_TRACK_PATH_MAX];
static char (*s_names)[MUSIC_TRACK_NAME_MAX];
static int s_count;

static int s_index = -1;
static music_state_t s_state = MUSIC_STATE_IDLE;
static bool s_paused_by_voice;
static uint32_t s_gen;
static char s_cur_name[MUSIC_TRACK_NAME_MAX];
static uint32_t s_pos_ms;
static uint32_t s_dur_ms;
static uint32_t s_src_rate;
static uint8_t s_src_ch;
static volatile bool s_decoding;

static uint8_t *s_in_buf;
static uint8_t *s_dec_buf;
static int16_t *s_mono_buf;
static int16_t *s_pcm_buf;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static void *alloc_pref_psram(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = malloc(size);
    }
    return p;
}

static bool has_ext(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot != NULL && strcasecmp(dot, ext) == 0;
}

static bool is_audio_name(const char *name)
{
    return has_ext(name, ".mp3") || has_ext(name, ".wav") || has_ext(name, ".flac");
}

static esp_audio_simple_dec_type_t type_from_path(const char *path)
{
    if (has_ext(path, ".mp3")) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    }
    if (has_ext(path, ".wav")) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
    }
    if (has_ext(path, ".flac")) {
        return ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    }
    return ESP_AUDIO_SIMPLE_DEC_TYPE_NONE;
}

/* ------------------------------------------------------------------------- */
/* Library scan                                                              */
/* ------------------------------------------------------------------------- */

static void scan_dir(const char *dir, int depth, int *count)
{
    if (depth > 2 || *count >= MUSIC_MAX_TRACKS) {
        return;
    }
    DIR *d = opendir(dir);
    if (d == NULL) {
        ESP_LOGW(TAG, "Cannot open directory %s (errno=%d)", dir, errno);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (name[0] == '.' || name[0] == '$') {
            continue;
        }
        if (strcasecmp(name, "System Volume Information") == 0 || strcasecmp(name, "RECYCLER") == 0) {
            continue;
        }
        if (*count >= MUSIC_MAX_TRACKS) {
            continue;
        }

        char path[MUSIC_TRACK_PATH_MAX];
        int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
        if (n <= 0 || n >= (int)sizeof(path)) {
            continue;
        }

        struct stat st;
        if (stat(path, &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < 2) {
                scan_dir(path, depth + 1, count);
            }
            continue;
        }
        if (!is_audio_name(name)) {
            continue;
        }

        int i = *count;
        strlcpy(s_paths[i], path, MUSIC_TRACK_PATH_MAX);
        char stem[MUSIC_TRACK_NAME_MAX];
        strlcpy(stem, name, sizeof(stem));
        char *dot = strrchr(stem, '.');
        if (dot != NULL) {
            *dot = '\0';
        }
        strlcpy(s_names[i], stem, MUSIC_TRACK_NAME_MAX);
        (*count)++;
    }
    closedir(d);
}

/* Keeps names and paths paired while sorting the playlist by song name. */
static void sort_library(int count)
{
    for (int i = 1; i < count; ++i) {
        char name[MUSIC_TRACK_NAME_MAX];
        char path[MUSIC_TRACK_PATH_MAX];
        strlcpy(name, s_names[i], sizeof(name));
        strlcpy(path, s_paths[i], sizeof(path));
        int j = i - 1;
        while (j >= 0 && strcasecmp(s_names[j], name) > 0) {
            strlcpy(s_names[j + 1], s_names[j], MUSIC_TRACK_NAME_MAX);
            strlcpy(s_paths[j + 1], s_paths[j], MUSIC_TRACK_PATH_MAX);
            j--;
        }
        strlcpy(s_names[j + 1], name, MUSIC_TRACK_NAME_MAX);
        strlcpy(s_paths[j + 1], path, MUSIC_TRACK_PATH_MAX);
    }
}

static void rescan_library(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int count = 0;
    if (usb_storage_is_mounted()) {
        scan_dir(USB_STORAGE_MOUNT_PATH, 0, &count);
        if (count > 1) {
            sort_library(count);
        }
    }
    s_count = count;
    if (s_index >= count) {
        s_index = -1;
    }
    xSemaphoreGive(s_mutex);

    if (count > 0) {
        ESP_LOGI(TAG, "Music library: %d track(s) found on %s", count, USB_STORAGE_MOUNT_PATH);
        for (int i = 0; i < count && i < 12; ++i) {
            ESP_LOGI(TAG, "  [%d] %s", i + 1, s_names[i]);
        }
        if (count > 12) {
            ESP_LOGI(TAG, "  ... and %d more", count - 12);
        }
    } else {
        ESP_LOGW(TAG, "No MP3/WAV/FLAC files found on the U disk");
    }
}

static void on_usb_event(bool mounted)
{
    if (mounted) {
        rescan_library();
        return;
    }

    /* Stop playback and wait for the decode task to close its file before the
     * VFS is unmounted. */
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool was_active = s_state != MUSIC_STATE_IDLE || s_decoding;
    s_state = MUSIC_STATE_IDLE;
    s_index = -1;
    s_paused_by_voice = false;
    s_gen++;
    s_count = 0;
    s_cur_name[0] = '\0';
    s_pos_ms = 0;
    s_dur_ms = 0;
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);

    for (int waited = 0; s_decoding && waited < 2500; waited += 10) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (s_decoding) {
        ESP_LOGW(TAG, "Music task still decoding during unmount; files may be interrupted");
    } else if (was_active) {
        ESP_LOGI(TAG, "Playback stopped: U disk removed");
    }
}

/* ------------------------------------------------------------------------- */
/* Resampling: linear interpolation to 24 kHz mono                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    uint32_t src_rate;
    double step;
    double pos;
    int16_t prev;
    bool has_prev;
} resampler_t;

static void resampler_init(resampler_t *r, uint32_t src_rate)
{
    r->src_rate = src_rate;
    r->step = (double)src_rate / (double)AUDIO_SAMPLE_RATE;
    r->pos = 0.0;
    r->prev = 0;
    r->has_prev = false;
}

static int resampler_process(resampler_t *r, const int16_t *in, int n, int16_t *out, int out_cap)
{
    if (n <= 0) {
        return 0;
    }
    if (r->src_rate == AUDIO_SAMPLE_RATE) {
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

static int downmix_to_mono(const int16_t *src, int frames, int channels, int16_t *dst)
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

/* 24-bit packed little-endian PCM -> 16-bit mono (takes the top 16 bits). */
static int downmix_24_to_mono(const uint8_t *src, int frames, int channels, int16_t *dst)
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
        int32_t m = sum / channels;
        if (m > 32767) {
            m = 32767;
        } else if (m < -32768) {
            m = -32768;
        }
        dst[i] = (int16_t)m;
    }
    return frames;
}

/* Waits until local audio may write (paused / TTS preemption are handled here).
 * Returns false when the current track was cancelled or stopped. */
static bool write_pcm_wait(const int16_t *pcm, size_t n, uint32_t gen)
{
    int spins = 0;
    for (;;) {
        music_state_t st;
        uint32_t g;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        st = s_state;
        g = s_gen;
        xSemaphoreGive(s_mutex);
        if (g != gen || st == MUSIC_STATE_IDLE) {
            return false;
        }
        if (st == MUSIC_STATE_PAUSED) {
            audio_music_end();
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (!audio_music_begin()) {
            /* Cloud TTS owns the speaker right now. */
            if (spins++ < 3 || (spins % 50) == 0) {
                ESP_LOGW(TAG, "music write waiting: begin failed (state=%d gen=%u/%u)", (int)st, (unsigned)g, (unsigned)gen);
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (audio_music_write(pcm, n)) {
            return true;
        }
        if (spins++ < 5) {
            ESP_LOGW(TAG, "music write failed (%u samples), retrying", (unsigned)n);
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

/* ------------------------------------------------------------------------- */
/* Decode + play one track. Returns true on natural end (advance to next).   */
/* ------------------------------------------------------------------------- */

/* Reads the FLAC STREAMINFO block to get an exact duration (FLAC decoders
 * often report bitrate 0). Returns 0 when the header cannot be parsed. */
static uint32_t probe_flac_duration_ms(FILE *fp)
{
    uint8_t hdr[10];
    if (fseek(fp, 0, SEEK_SET) != 0 || fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr)) {
        return 0;
    }
    long off = 0;
    if (memcmp(hdr, "ID3", 3) == 0) {
        off = 10 + (((long)(hdr[6] & 0x7F) << 21) | ((long)(hdr[7] & 0x7F) << 14) |
                    ((long)(hdr[8] & 0x7F) << 7) | (long)(hdr[9] & 0x7F));
    }
    if (fseek(fp, off, SEEK_SET) != 0) {
        return 0;
    }
    uint8_t blk[4];
    if (fread(blk, 1, sizeof(blk), fp) != sizeof(blk) || memcmp(blk, "fLaC", 4) != 0) {
        return 0;
    }
    if (fread(blk, 1, sizeof(blk), fp) != sizeof(blk)) {
        return 0;
    }
    uint32_t blk_len = ((uint32_t)blk[1] << 16) | ((uint32_t)blk[2] << 8) | blk[3];
    if ((blk[0] & 0x7F) != 0 || blk_len < 18) {
        return 0;
    }
    uint8_t si[18];
    if (fread(si, 1, sizeof(si), fp) != sizeof(si)) {
        return 0;
    }
    uint64_t v = 0;
    for (int i = 10; i < 18; ++i) {
        v = (v << 8) | si[i];
    }
    uint32_t rate = (uint32_t)((v >> 44) & 0xFFFFF);
    uint64_t total = v & 0xFFFFFFFFFULL;
    if (rate == 0 || total == 0) {
        return 0;
    }
    uint64_t ms = total * 1000ULL / rate;
    return ms < 6ULL * 3600ULL * 1000ULL ? (uint32_t)ms : 0;
}

static bool play_track(int idx, uint32_t gen)
{
    char path[MUSIC_TRACK_PATH_MAX];
    char display[MUSIC_TRACK_NAME_MAX];
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    strlcpy(path, s_paths[idx], sizeof(path));
    strlcpy(display, s_names[idx], sizeof(display));
    xSemaphoreGive(s_mutex);

    esp_audio_simple_dec_type_t type = type_from_path(path);
    if (type == ESP_AUDIO_SIMPLE_DEC_TYPE_NONE) {
        return true;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        ESP_LOGE(TAG, "Cannot open %s (errno=%d); skipping", path, errno);
        vTaskDelay(pdMS_TO_TICKS(300));
        return true;
    }
    s_decoding = true;

    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint32_t probed_dur = type == ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC ? probe_flac_duration_ms(fp) : 0;
    fseek(fp, 0, SEEK_SET);

    uint8_t dummy_cfg[64] = {0};
    esp_audio_simple_dec_cfg_t dcfg = {
        .dec_type = type,
        .dec_cfg = dummy_cfg,
        .cfg_size = 0,
        .use_frame_dec = false,
    };
    esp_audio_simple_dec_handle_t dec = NULL;
    esp_audio_err_t aerr = esp_audio_simple_dec_open(&dcfg, &dec);
    if (aerr != ESP_AUDIO_ERR_OK || dec == NULL) {
        ESP_LOGE(TAG, "Decoder open failed for %s (%d); skipping", display, (int)aerr);
        fclose(fp);
        s_decoding = false;
        vTaskDelay(pdMS_TO_TICKS(200));
        return true;
    }

    resampler_t rs = {0};
    bool info_ready = false;
    uint32_t src_rate = AUDIO_SAMPLE_RATE;
    int src_ch = 1;
    int src_bits = 16;
    uint32_t total_frames = 0;
    bool finished = false;
    bool cancelled = false;
    int no_progress = 0;

    for (;;) {
        music_state_t st;
        uint32_t g;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        st = s_state;
        g = s_gen;
        xSemaphoreGive(s_mutex);
        if (g != gen || st == MUSIC_STATE_IDLE) {
            cancelled = true;
            break;
        }
        if (st == MUSIC_STATE_PAUSED) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        size_t n = fread(s_in_buf, 1, IN_BUF_SIZE, fp);
        if (n == 0) {
            finished = true;
            break;
        }

        esp_audio_simple_dec_raw_t raw = {
            .buffer = s_in_buf,
            .len = (uint32_t)n,
            .eos = feof(fp) != 0,
            .consumed = 0,
            .frame_recover = ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE,
        };

        while (raw.len > 0) {
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            st = s_state;
            g = s_gen;
            xSemaphoreGive(s_mutex);
            if (g != gen || st == MUSIC_STATE_IDLE) {
                cancelled = true;
                break;
            }
            if (st == MUSIC_STATE_PAUSED) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }

            esp_audio_simple_dec_out_t out_frame = {
                .buffer = s_dec_buf,
                .len = DEC_OUT_BUF_SIZE,
                .needed_size = 0,
                .decoded_size = 0,
            };
            aerr = esp_audio_simple_dec_process(dec, &raw, &out_frame);
            if (aerr == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                ESP_LOGW(TAG, "Decoder output buffer too small (needs %u bytes); dropping chunk",
                         (unsigned)out_frame.needed_size);
                raw.len = 0;
                finished = true;
                break;
            }
            if (aerr != ESP_AUDIO_ERR_OK) {
                ESP_LOGW(TAG, "Decode error %d in %s; skipping track", (int)aerr, display);
                finished = true;
                break;
            }

            if (out_frame.decoded_size > 0) {
                if (!info_ready) {
                    info_ready = true;
                    esp_audio_simple_dec_info_t di = {0};
                    if (esp_audio_simple_dec_get_info(dec, &di) == ESP_AUDIO_ERR_OK && di.sample_rate > 0) {
                        src_rate = di.sample_rate;
                        src_ch = di.channel > 0 ? di.channel : 1;
                        src_bits = di.bits_per_sample != 0 ? (int)di.bits_per_sample : 16;
                        if (src_bits != 16 && src_bits != 24) {
                            ESP_LOGW(TAG, "Unsupported %d-bit audio in %s; skipping", src_bits, display);
                            finished = true;
                            break;
                        }
                        uint32_t dur = probed_dur;
                        uint32_t br = di.bitrate;
                        if (dur == 0 && br > 0 && br < 8000) {
                            br *= 1000; /* some codecs report kbps */
                        }
                        if (dur == 0 && br >= 8000 && fsize > 0) {
                            uint64_t ms = (uint64_t)fsize * 8ULL * 1000ULL / (uint64_t)br;
                            if (ms > 0 && ms < 6ULL * 3600ULL * 1000ULL) {
                                dur = (uint32_t)ms;
                            }
                        }
                        resampler_init(&rs, src_rate);
                        xSemaphoreTake(s_mutex, portMAX_DELAY);
                        s_src_rate = src_rate;
                        s_src_ch = (uint8_t)src_ch;
                        s_dur_ms = dur;
                        xSemaphoreGive(s_mutex);
                        ESP_LOGI(TAG, "Playing \"%s\": %u Hz, %d ch, ~%u s", display,
                                 (unsigned)src_rate, src_ch, (unsigned)(dur / 1000));
                    }
                }

                int total_samples = (int)(out_frame.decoded_size / (src_bits / 8));
                int frames = total_samples / src_ch;
                if (frames > 0) {
                    int mono;
                    if (src_bits == 24) {
                        mono = downmix_24_to_mono(s_dec_buf, frames, src_ch, s_mono_buf);
                    } else {
                        mono = downmix_to_mono((const int16_t *)s_dec_buf, frames, src_ch, s_mono_buf);
                    }
                    int out_n = resampler_process(&rs, s_mono_buf, mono, s_pcm_buf, PCM_OUT_MAX);
                    if (out_n > 0) {
                        if (!write_pcm_wait(s_pcm_buf, (size_t)out_n, gen)) {
                            cancelled = true;
                            break;
                        }
                        total_frames += (uint32_t)mono;
                        if (src_rate > 0) {
                            uint32_t pos = (uint32_t)((uint64_t)total_frames * 1000ULL / src_rate);
                            xSemaphoreTake(s_mutex, portMAX_DELAY);
                            s_pos_ms = pos;
                            xSemaphoreGive(s_mutex);
                        }
                    }
                }
            }

            if (out_frame.decoded_size > 0) {
                no_progress = 0;
            }
            if (raw.consumed == 0) {
                /* Decoder wants more input before it can emit a frame. */
                if (++no_progress > 200) {
                    ESP_LOGW(TAG, "Decoder made no progress on %s; skipping", display);
                    finished = true;
                }
                break;
            }
            raw.len -= raw.consumed;
            raw.buffer += raw.consumed;
        }

        if (cancelled || finished) {
            break;
        }
        if (feof(fp)) {
            finished = true;
            break;
        }
    }

    esp_audio_simple_dec_close(dec);
    fclose(fp);
    s_decoding = false;

    if (cancelled) {
        audio_music_end();
    } else if (finished) {
        ESP_LOGI(TAG, "Finished track \"%s\"", display);
    }
    if (finished) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_gen == gen && s_dur_ms > 0) {
            s_pos_ms = s_dur_ms;
        }
        xSemaphoreGive(s_mutex);
    }
    return finished && !cancelled;
}

/* ------------------------------------------------------------------------- */
/* Player task                                                               */
/* ------------------------------------------------------------------------- */

static void player_task(void *arg)
{
    (void)arg;
    uint32_t handled_gen = 0;
    bool have_handled = false;

    for (;;) {
        music_state_t st;
        int idx;
        int count;
        uint32_t gen;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        st = s_state;
        idx = s_index;
        count = s_count;
        gen = s_gen;
        xSemaphoreGive(s_mutex);

        if (st == MUSIC_STATE_PLAYING && idx >= 0 && idx < count && (!have_handled || gen != handled_gen)) {
            handled_gen = gen;
            have_handled = true;
            bool eof = play_track(idx, gen);
            if (eof) {
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                if (s_state == MUSIC_STATE_PLAYING && s_gen == gen && s_count > 0) {
                    int next = (idx + 1) % s_count;
                    s_index = next;
                    strlcpy(s_cur_name, s_names[next], sizeof(s_cur_name));
                    s_pos_ms = 0;
                    s_dur_ms = 0;
                    s_gen++;
                }
                xSemaphoreGive(s_mutex);
            }
            xSemaphoreGive(s_cmd_sem);
            continue;
        }
        xSemaphoreTake(s_cmd_sem, pdMS_TO_TICKS(50));
    }
}

/* ------------------------------------------------------------------------- */
/* Transport controls (s_mutex must be held for *_locked helpers)            */
/* ------------------------------------------------------------------------- */

static bool play_index_locked(int index)
{
    if (index < 0 || index >= s_count) {
        return false;
    }
    s_index = index;
    strlcpy(s_cur_name, s_names[index], sizeof(s_cur_name));
    s_state = MUSIC_STATE_PLAYING;
    s_paused_by_voice = false;
    s_pos_ms = 0;
    s_dur_ms = 0;
    s_src_rate = 0;
    s_src_ch = 0;
    s_gen++;
    return true;
}

bool music_player_play_index(int index)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = play_index_locked(index);
    xSemaphoreGive(s_mutex);
    if (ok) {
        xSemaphoreGive(s_cmd_sem);
    }
    return ok;
}

bool music_player_play(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = false;
    if (s_count > 0) {
        if (s_state == MUSIC_STATE_PAUSED && s_index >= 0 && s_index < s_count) {
            s_state = MUSIC_STATE_PLAYING;
            s_paused_by_voice = false;
            ok = true;
        } else if (s_state == MUSIC_STATE_PLAYING) {
            ok = true;
        } else {
            int idx = (s_index >= 0 && s_index < s_count) ? s_index : 0;
            ok = play_index_locked(idx);
        }
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
    return ok;
}

bool music_player_pause(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = false;
    if (s_state == MUSIC_STATE_PLAYING) {
        s_state = MUSIC_STATE_PAUSED;
        ok = true;
    } else if (s_state == MUSIC_STATE_PAUSED) {
        s_paused_by_voice = false;
        ok = true;
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
    return ok;
}

bool music_player_resume(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = false;
    if (s_state == MUSIC_STATE_PLAYING) {
        s_paused_by_voice = false;
        ok = true;
    } else if (s_state == MUSIC_STATE_PAUSED && s_index >= 0 && s_index < s_count) {
        s_state = MUSIC_STATE_PLAYING;
        s_paused_by_voice = false;
        ok = true;
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
    return ok;
}

bool music_player_stop(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state = MUSIC_STATE_IDLE;
    s_index = -1;
    s_paused_by_voice = false;
    s_cur_name[0] = '\0';
    s_pos_ms = 0;
    s_dur_ms = 0;
    s_gen++;
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
    return true;
}

static bool step_track(int delta)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool ok = false;
    if (s_count > 0) {
        int base = (s_index >= 0 && s_index < s_count) ? s_index : 0;
        int next = (base + delta + s_count) % s_count;
        ok = play_index_locked(next);
    }
    xSemaphoreGive(s_mutex);
    if (ok) {
        xSemaphoreGive(s_cmd_sem);
    }
    return ok;
}

bool music_player_next(void)
{
    return step_track(1);
}

bool music_player_prev(void)
{
    return step_track(-1);
}

bool music_player_toggle(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    music_state_t st = s_state;
    xSemaphoreGive(s_mutex);
    if (st == MUSIC_STATE_PLAYING) {
        return music_player_pause();
    }
    return music_player_play();
}

/* ------------------------------------------------------------------------- */
/* Voice arbitration                                                         */
/* ------------------------------------------------------------------------- */

void music_player_pause_for_voice(void)
{
    if (s_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state == MUSIC_STATE_PLAYING) {
        s_state = MUSIC_STATE_PAUSED;
        s_paused_by_voice = true;
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
}

void music_player_resume_after_voice(void)
{
    if (s_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_paused_by_voice) {
        s_paused_by_voice = false;
        if (s_state == MUSIC_STATE_PAUSED && s_index >= 0 && s_index < s_count) {
            s_state = MUSIC_STATE_PLAYING;
        }
    }
    xSemaphoreGive(s_mutex);
    xSemaphoreGive(s_cmd_sem);
}

bool music_player_paused_by_voice(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool v = s_paused_by_voice;
    xSemaphoreGive(s_mutex);
    return v;
}

/* ------------------------------------------------------------------------- */
/* Status / list                                                             */
/* ------------------------------------------------------------------------- */

bool music_player_is_mounted(void)
{
    return usb_storage_is_mounted();
}

bool music_player_has_tracks(void)
{
    if (s_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int c = s_count;
    xSemaphoreGive(s_mutex);
    return c > 0;
}

void music_player_get_status(music_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->mounted = usb_storage_is_mounted();
    out->volume = audio_get_volume();
    if (s_mutex == NULL) {
        out->current_index = -1;
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    out->track_count = s_count;
    out->current_index = s_index;
    strlcpy(out->current_name, s_cur_name, sizeof(out->current_name));
    out->state = s_state;
    out->paused_by_voice = s_paused_by_voice;
    out->position_ms = s_pos_ms;
    out->duration_ms = s_dur_ms;
    out->source_rate = s_src_rate;
    out->source_channels = s_src_ch;
    xSemaphoreGive(s_mutex);
}

int music_player_format_list(char *buf, size_t buf_size, int max_items)
{
    if (buf == NULL || buf_size == 0) {
        return 0;
    }
    buf[0] = '\0';
    if (s_mutex == NULL) {
        return 0;
    }
    int written = 0;
    size_t used = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int limit = s_count < max_items ? s_count : max_items;
    for (int i = 0; i < limit; ++i) {
        int n = snprintf(buf + used, buf_size - used, "%s%d. %s", i == 0 ? "" : "；", i + 1, s_names[i]);
        if (n <= 0 || (size_t)n >= buf_size - used) {
            break;
        }
        used += (size_t)n;
        written++;
    }
    xSemaphoreGive(s_mutex);
    return written;
}

/* ------------------------------------------------------------------------- */
/* Song lookup                                                               */
/* ------------------------------------------------------------------------- */

static void normalize_copy(const char *src, char *dst, size_t dst_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_size; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '-' || c == '_' || c == '.' || c == '\'' || c == '\"') {
            continue;
        }
        if (c == 0xE3 && (unsigned char)src[i + 1] == 0x80 && (unsigned char)src[i + 2] == 0x80) {
            continue; /* ideographic space U+3000 */
        }
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - 'A' + 'a');
        }
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

int music_player_find(const char *query)
{
    if (query == NULL || s_mutex == NULL) {
        return -1;
    }
    char q[MUSIC_TRACK_NAME_MAX * 2];
    normalize_copy(query, q, sizeof(q));
    if (q[0] == '\0') {
        return -1;
    }

    int best = -1;
    int best_score = 0;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_count; ++i) {
        char n[MUSIC_TRACK_NAME_MAX * 2];
        normalize_copy(s_names[i], n, sizeof(n));
        if (n[0] == '\0') {
            continue;
        }
        if (strstr(n, q) != NULL) {
            best = i;
            xSemaphoreGive(s_mutex);
            return best;
        }
    }

    /* No exact substring: split the request on "的" / "之" / "唱" and score
     * tracks by how many segments appear in the name. */
    static const char *seps[] = {"的", "之", "演唱", "唱的"};
    char segs[6][MUSIC_TRACK_NAME_MAX];
    int seg_count = 0;
    char work[MUSIC_TRACK_NAME_MAX * 2];
    strlcpy(work, q, sizeof(work));
    char *cur = work;
    while (seg_count < 6) {
        char *hit = NULL;
        int hit_len = 0;
        for (size_t k = 0; k < sizeof(seps) / sizeof(seps[0]); ++k) {
            char *p = strstr(cur, seps[k]);
            if (p != NULL && (hit == NULL || p < hit)) {
                hit = p;
                hit_len = (int)strlen(seps[k]);
            }
        }
        if (hit == NULL) {
            if (*cur != '\0') {
                strlcpy(segs[seg_count++], cur, sizeof(segs[0]));
            }
            break;
        }
        if (hit > cur) {
            size_t len = (size_t)(hit - cur);
            if (len >= sizeof(segs[0])) {
                len = sizeof(segs[0]) - 1;
            }
            memcpy(segs[seg_count], cur, len);
            segs[seg_count][len] = '\0';
            seg_count++;
        }
        cur = hit + hit_len;
    }

    if (seg_count > 0) {
        for (int i = 0; i < s_count; ++i) {
            char n[MUSIC_TRACK_NAME_MAX * 2];
            normalize_copy(s_names[i], n, sizeof(n));
            int score = 0;
            for (int s = 0; s < seg_count; ++s) {
                if (segs[s][0] != '\0' && strlen(segs[s]) >= 6 && strstr(n, segs[s]) != NULL) {
                    score++;
                }
            }
            if (score > best_score) {
                best_score = score;
                best = i;
            }
        }
    }
    xSemaphoreGive(s_mutex);
    return best_score > 0 ? best : -1;
}

bool music_player_play_song(const char *query)
{
    int idx = music_player_find(query);
    if (idx < 0) {
        return false;
    }
    return music_player_play_index(idx);
}

/* ------------------------------------------------------------------------- */
/* STT keyword matching (fast local path)                                    */
/* ------------------------------------------------------------------------- */

static bool contains_any(const char *text, const char *const *kws, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        if (strstr(text, kws[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static bool is_generic_song_word(const char *s)
{
    static const char *const generic[] = {
        "", "音乐", "歌", "歌曲", "歌儿", "首歌", "点音乐", "点歌", "一下", "一些", "点", "些",
        "音乐吧", "歌吧", "歌曲吧", "歌听", "音乐听", "歌曲听", "首", "一首",
    };
    for (size_t i = 0; i < sizeof(generic) / sizeof(generic[0]); ++i) {
        if (strcmp(s, generic[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void trim_song_remainder(char *s)
{
    /* Strip leading spaces and common filler/quantifier words. */
    static const char *const lead[] = {" ", "　", "一下", "一首", "首", "点", "些", "的"};
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0; i < sizeof(lead) / sizeof(lead[0]); ++i) {
            size_t len = strlen(lead[i]);
            if (strncmp(s, lead[i], len) == 0) {
                memmove(s, s + len, strlen(s + len) + 1);
                changed = true;
            }
        }
    }
    /* Strip trailing punctuation and modal particles. */
    static const char *const tail[] = {"吧", "啊", "呀", "呢", "嘛", "。", "！", "!", "，", ",", "？", "?", " ", "　"};
    changed = true;
    while (changed && s[0] != '\0') {
        changed = false;
        size_t total = strlen(s);
        for (size_t i = 0; i < sizeof(tail) / sizeof(tail[0]); ++i) {
            size_t len = strlen(tail[i]);
            if (total >= len && strcmp(s + total - len, tail[i]) == 0) {
                s[total - len] = '\0';
                changed = true;
                break;
            }
        }
    }
}

music_intent_t music_player_parse_stt(const char *text, char *name_out, size_t name_size)
{
    if (name_out != NULL && name_size > 0) {
        name_out[0] = '\0';
    }
    if (text == NULL || s_mutex == NULL) {
        return MUSIC_INTENT_NONE;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int count = s_count;
    xSemaphoreGive(s_mutex);
    if (count <= 0) {
        return MUSIC_INTENT_NONE;
    }

    static const char *const next_kw[] = {
        "下一首", "下一曲", "下一首歌", "下首歌", "切歌", "换一首", "换首歌", "换一首歌", "下首",
    };
    static const char *const prev_kw[] = {
        "上一首", "上一曲", "上一首歌", "前一首", "前一首歌",
    };
    static const char *const stop_kw[] = {
        "停止播放", "停止音乐", "停止放歌", "关闭音乐", "关掉音乐", "别放了", "不要放了", "退出播放", "别唱了",
    };
    static const char *const pause_kw[] = {
        "暂停", "停一下音乐", "音乐停一下",
    };
    static const char *const resume_kw[] = {
        "继续播放", "继续放", "继续听", "接着放", "接着播", "恢复播放", "重新播放",
    };

    if (contains_any(text, next_kw, sizeof(next_kw) / sizeof(next_kw[0]))) {
        return MUSIC_INTENT_NEXT;
    }
    if (contains_any(text, prev_kw, sizeof(prev_kw) / sizeof(prev_kw[0]))) {
        return MUSIC_INTENT_PREV;
    }
    if (contains_any(text, stop_kw, sizeof(stop_kw) / sizeof(stop_kw[0]))) {
        return MUSIC_INTENT_STOP;
    }
    if (contains_any(text, pause_kw, sizeof(pause_kw) / sizeof(pause_kw[0]))) {
        return MUSIC_INTENT_PAUSE;
    }
    if (contains_any(text, resume_kw, sizeof(resume_kw) / sizeof(resume_kw[0]))) {
        return MUSIC_INTENT_RESUME;
    }

    static const char *const play_kw[] = {
        "播放一首", "播放首", "播放一下", "播放音乐", "播放歌曲", "播放歌", "播放",
        "放一首", "放一首歌", "放首歌", "放首", "放音乐", "放点音乐", "放歌曲", "放点歌", "放歌", "放一下",
        "来一首", "来首歌", "来首", "来点音乐", "来点歌", "来歌",
        "听一下音乐", "听音乐", "听一首", "听首歌", "听歌", "听",
        "放",
    };

    const char *best = NULL;
    size_t best_len = 0;
    const char *best_pos = NULL;
    for (size_t i = 0; i < sizeof(play_kw) / sizeof(play_kw[0]); ++i) {
        const char *p = strstr(text, play_kw[i]);
        if (p == NULL) {
            continue;
        }
        if (best_pos == NULL || p < best_pos || (p == best_pos && strlen(play_kw[i]) > best_len)) {
            best_pos = p;
            best = play_kw[i];
            best_len = strlen(play_kw[i]);
        }
    }
    if (best == NULL) {
        return MUSIC_INTENT_NONE;
    }

    char rest[MUSIC_TRACK_NAME_MAX * 2];
    strlcpy(rest, best_pos + best_len, sizeof(rest));
    trim_song_remainder(rest);

    if (is_generic_song_word(rest)) {
        return MUSIC_INTENT_PLAY;
    }
    int idx = music_player_find(rest);
    if (idx < 0) {
        return MUSIC_INTENT_NONE; /* not a known song: let the cloud LLM answer */
    }
    if (name_out != NULL && name_size > 0) {
        strlcpy(name_out, rest, name_size);
    }
    return MUSIC_INTENT_PLAY_SONG;
}

bool music_player_execute_intent(music_intent_t intent, const char *name)
{
    switch (intent) {
    case MUSIC_INTENT_PLAY:
        return music_player_play();
    case MUSIC_INTENT_PLAY_SONG:
        return name != NULL && music_player_play_song(name);
    case MUSIC_INTENT_PAUSE:
        return music_player_pause();
    case MUSIC_INTENT_RESUME:
        return music_player_resume();
    case MUSIC_INTENT_STOP:
        return music_player_stop();
    case MUSIC_INTENT_NEXT:
        return music_player_next();
    case MUSIC_INTENT_PREV:
        return music_player_prev();
    case MUSIC_INTENT_NONE:
    default:
        return false;
    }
}

/* ------------------------------------------------------------------------- */
/* Init                                                                      */
/* ------------------------------------------------------------------------- */

void music_player_init(void)
{
    if (s_mutex != NULL) {
        return;
    }
    s_mutex = xSemaphoreCreateMutex();
    s_cmd_sem = xSemaphoreCreateBinary();

    s_paths = alloc_pref_psram((size_t)MUSIC_MAX_TRACKS * MUSIC_TRACK_PATH_MAX);
    s_names = alloc_pref_psram((size_t)MUSIC_MAX_TRACKS * MUSIC_TRACK_NAME_MAX);
    s_in_buf = alloc_pref_psram(IN_BUF_SIZE);
    s_dec_buf = alloc_pref_psram(DEC_OUT_BUF_SIZE);
    s_mono_buf = alloc_pref_psram((size_t)MONO_BUF_MAX * sizeof(int16_t));
    s_pcm_buf = alloc_pref_psram((size_t)PCM_OUT_MAX * sizeof(int16_t));

    if (s_mutex == NULL || s_cmd_sem == NULL || s_paths == NULL || s_names == NULL ||
        s_in_buf == NULL || s_dec_buf == NULL || s_mono_buf == NULL || s_pcm_buf == NULL) {
        ESP_LOGE(TAG, "Music player init failed: out of memory");
        return;
    }

    esp_audio_err_t err = esp_audio_dec_register_default();
    if (err != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "esp_audio_dec_register_default: %d", (int)err);
    }
    err = esp_audio_simple_dec_register_default();
    if (err != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "esp_audio_simple_dec_register_default: %d", (int)err);
    }

    usb_storage_register_cb(on_usb_event);

    if (xTaskCreate(player_task, "music_player", PLAYER_TASK_STACK, NULL, 5, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create music player task");
        return;
    }
    ESP_LOGI(TAG, "Music player ready (MP3/WAV/FLAC from %s)", USB_STORAGE_MOUNT_PATH);
}
