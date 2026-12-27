#include "audio.h"
#include "board_config.h"
#include "wake_word.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_opus_enc.h"
#include "esp_opus_dec.h"
#include "esp_audio_types.h"
#include "sdkconfig.h"

static const char *TAG = "audio";

#define CAPTURE_CHUNK_24K       720                         /* 30 ms @ 24 kHz */
#define CAPTURE_CHUNK_16K       (CAPTURE_CHUNK_24K * 2 / 3) /* 480 samples @ 16 kHz */
#define MAX_FRAME_SAMPLES       1920                        /* up to 120 ms @ 16 kHz */
#define ENCODE_OUT_BUF_SIZE     2048
#define DECODE_OUT_BUF_SIZE     8192
#define PLAYBACK_MAX_PACKETS    512

typedef enum {
    CAP_OFF = 0,
    CAP_WAKE,       /* always-on wake word detection */
    CAP_UPLINK,     /* microphone streaming to the cloud */
} capture_mode_t;

typedef struct play_packet {
    struct play_packet *next;
    uint32_t generation;
    uint16_t len;
    uint8_t data[];
} play_packet_t;

/* Codec / I2S handles */
static i2c_master_bus_handle_t s_i2c_bus;
static i2s_chan_handle_t s_tx_chan;
static i2s_chan_handle_t s_rx_chan;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_gpio_if_t *s_gpio_if;
static const audio_codec_if_t *s_codec_if;
static esp_codec_dev_handle_t s_codec_dev;

/* Opus handles. Protected by s_lock. */
static void *s_encoder;
static void *s_decoder;
static int s_enc_frame_samples;
static int s_enc_out_buf_size;

/* One lock serializes codec I/O, queue mutation and decoder reset. */
static SemaphoreHandle_t s_lock;
/* Serialises speaker writes (cloud TTS vs. local music). Never taken while
 * holding s_lock; s_lock may be taken briefly underneath it. */
static SemaphoreHandle_t s_tx_lock;
/* Number of codec I/O calls currently in flight (protected by s_lock).
 * Blocking reads/writes run without s_lock so capture and music do not
 * starve each other; codec close waits for this to drop to zero. */
static volatile int s_io_active;
static bool s_codec_open;
static bool s_input_on;
static bool s_output_on;
/* Speaker output ownership: cloud TTS has priority, local U-disk music uses
 * the same 24 kHz mono path when TTS is idle. */
static bool s_local_active;
static bool s_tts_active;
static int s_volume = CONFIG_JARVIS_OUTPUT_VOLUME;

/* Capture state */
static volatile int s_cap_mode = CAP_OFF;
static TaskHandle_t s_capture_task;
static SemaphoreHandle_t s_capture_done;
static audio_uplink_cb_t s_uplink_cb;
static audio_wake_cb_t s_wake_cb;
static volatile bool s_wake_fired;
static bool s_wake_available;
static int16_t s_cap_24k[CAPTURE_CHUNK_24K];
static int16_t s_cap_16k_chunk[CAPTURE_CHUNK_16K];
static int16_t s_cap_16k_acc[MAX_FRAME_SAMPLES];
static uint8_t s_enc_out[ENCODE_OUT_BUF_SIZE];
static uint32_t s_tx_frames;
static int s_tx_peak;

/* Simple energy VAD for the uplink path (drives follow-up timeouts). */
static bool s_vad_speech;
static uint32_t s_vad_noise_rms = 180;
static int s_vad_above;
static int s_vad_below;

/* Playback state */
static TaskHandle_t s_play_task;
static SemaphoreHandle_t s_play_wake;
static play_packet_t *s_play_head;
static play_packet_t *s_play_tail;
static int s_play_count;
static uint32_t s_play_generation;
static bool s_play_ended;
static bool s_play_drained = true;
static bool s_play_busy;
static int16_t s_dec_pcm[DECODE_OUT_BUF_SIZE / sizeof(int16_t)];

static audio_state_t s_state = AUDIO_STATE_IDLE;

/* ------------------------------------------------------------------------- */
/* Codec control                                                             */
/* ------------------------------------------------------------------------- */

static esp_err_t init_codec(void)
{
    i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = AUDIO_I2C_SDA_GPIO,
        .scl_io_num = AUDIO_I2C_SCL_GPIO,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags.enable_internal_pullup = 1,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &s_i2c_bus));

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = 6,
        .dma_frame_num = 240,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_APLL,
#if SOC_I2S_HW_VERSION_2
            .ext_clk_freq_hz = 0,
#endif
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
#if SOC_I2S_HW_VERSION_2
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
#endif
        },
        .gpio_cfg = {
            .mclk = AUDIO_I2S_MCLK_GPIO,
            .bclk = AUDIO_I2S_BCLK_GPIO,
            .ws = AUDIO_I2S_WS_GPIO,
            .dout = AUDIO_I2S_DOUT_GPIO,
            .din = AUDIO_I2S_DIN_GPIO,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx_chan, &std_cfg));
    /* Do not enable the I2S channels here: esp_codec_dev enables/disables them
     * internally on open/close. Enabling them up front makes its set_fmt path
     * try to disable channels that are already stopped on later opens, which
     * logs "i2s_channel_disable: the channel has not been enabled yet". */

    audio_codec_i2s_cfg_t i2s_codec_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx_chan,
        .tx_handle = s_tx_chan,
        .clk_src = I2S_CLK_SRC_APLL,
    };
    s_data_if = audio_codec_new_i2s_data(&i2s_codec_cfg);
    if (s_data_if == nullptr) {
        ESP_LOGE(TAG, "Failed to create I2S data interface");
        return ESP_FAIL;
    }

    audio_codec_i2c_cfg_t i2c_codec_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c_bus,
        .clock_speed_hz = 400000,
    };
    s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_codec_cfg);
    if (s_ctrl_if == nullptr) {
        ESP_LOGE(TAG, "Failed to create I2C control interface");
        return ESP_FAIL;
    }

    /* ES8311 software reset as recommended by the datasheet initialization guide. */
    uint8_t reset_value = 0x1F;
    s_ctrl_if->write_reg(s_ctrl_if, 0x00, 1, &reset_value, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    s_gpio_if = audio_codec_new_gpio();
    if (s_gpio_if == nullptr) {
        ESP_LOGE(TAG, "Failed to create GPIO interface");
        return ESP_FAIL;
    }

    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = s_ctrl_if,
        .gpio_if = s_gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = AUDIO_PA_CTRL_GPIO,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .invert_mclk = false,
        .invert_sclk = false,
        .hw_gain = {
            .pa_voltage = 5.0f,
            .codec_dac_voltage = 3.3f,
        },
        .no_dac_ref = false,
        .mclk_div = 256,
    };
    s_codec_if = es8311_codec_new(&es8311_cfg);
    if (s_codec_if == nullptr) {
        ESP_LOGE(TAG, "Failed to create ES8311 codec interface");
        return ESP_FAIL;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = s_codec_if,
        .data_if = s_data_if,
    };
    s_codec_dev = esp_codec_dev_new(&dev_cfg);
    if (s_codec_dev == nullptr) {
        ESP_LOGE(TAG, "Failed to create codec device");
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "ES8311 ready: I2C SDA=%d SCL=%d, I2S MCLK=%d BCLK=%d WS=%d DIN=%d DOUT=%d, PA=%d",
             AUDIO_I2C_SDA_GPIO, AUDIO_I2C_SCL_GPIO, AUDIO_I2S_MCLK_GPIO, AUDIO_I2S_BCLK_GPIO,
             AUDIO_I2S_WS_GPIO, AUDIO_I2S_DIN_GPIO, AUDIO_I2S_DOUT_GPIO, AUDIO_PA_CTRL_GPIO);
    return ESP_OK;
}

/* Must be called with s_lock held. */
static void apply_codec_state_locked(void)
{
    const bool need_open = s_input_on || s_output_on;

    if (need_open && !s_codec_open) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = 1,
            .channel_mask = 0,
            .sample_rate = AUDIO_SAMPLE_RATE,
            .mclk_multiple = 0,
        };
        /* esp_codec_dev's set_fmt unconditionally disables both I2S channels
         * before reconfiguring the clock (even when they are already stopped),
         * which makes the IDF driver log "the channel has not been enabled yet"
         * on every open. Briefly enable them first so that disable is a no-op
         * with no error log; esp_codec_dev then enables them again after
         * applying the format, and disables them again on close. */
        i2s_channel_enable(s_tx_chan);
        i2s_channel_enable(s_rx_chan);
        int ret = esp_codec_dev_open(s_codec_dev, &fs);
        if (ret != ESP_CODEC_DEV_OK) {
            i2s_channel_disable(s_tx_chan);
            i2s_channel_disable(s_rx_chan);
            ESP_LOGE(TAG, "esp_codec_dev_open failed: %d", ret);
            return;
        }
        s_codec_open = true;
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_set_in_gain(s_codec_dev, 30.0f));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_set_out_vol(s_codec_dev, s_volume));
    } else if (!need_open && s_codec_open) {
        while (s_io_active > 0) {
            xSemaphoreGive(s_lock);
            vTaskDelay(pdMS_TO_TICKS(2));
            xSemaphoreTake(s_lock, portMAX_DELAY);
        }
        esp_codec_dev_close(s_codec_dev);
        s_codec_open = false;
    }

    /* The NS4150B is only useful for playback. The ES8311 driver enables PA
     * whenever the codec opens, so explicitly keep it muted while capturing. */
    if (s_output_on) {
        gpio_set_level(AUDIO_PA_CTRL_GPIO, 1);
    } else {
        gpio_set_level(AUDIO_PA_CTRL_GPIO, 0);
    }
}

/* ------------------------------------------------------------------------- */
/* Opus                                                                      */
/* ------------------------------------------------------------------------- */

static esp_err_t init_opus(void)
{
    esp_opus_enc_config_t enc_cfg = {
        .sample_rate = UPLINK_SAMPLE_RATE,
        .channel = ESP_AUDIO_MONO,
        .bits_per_sample = ESP_AUDIO_BIT16,
        .bitrate = ESP_OPUS_BITRATE_AUTO,
        .frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS,
        .application_mode = ESP_OPUS_ENC_APPLICATION_AUDIO,
        .complexity = 0,
        .enable_fec = false,
        .enable_dtx = false,
        .enable_vbr = true,
    };
    esp_audio_err_t err = esp_opus_enc_open(&enc_cfg, sizeof(enc_cfg), &s_encoder);
    if (err != ESP_AUDIO_ERR_OK || s_encoder == nullptr) {
        ESP_LOGE(TAG, "Opus encoder open failed: %d", err);
        return ESP_FAIL;
    }
    int in_bytes = 0;
    esp_opus_enc_get_frame_size(s_encoder, &in_bytes, &s_enc_out_buf_size);
    s_enc_frame_samples = in_bytes / (int)sizeof(int16_t);
    if (s_enc_frame_samples <= 0 || s_enc_frame_samples > MAX_FRAME_SAMPLES ||
        s_enc_out_buf_size <= 0 || s_enc_out_buf_size > ENCODE_OUT_BUF_SIZE) {
        ESP_LOGE(TAG, "Unexpected Opus frame sizes: in=%d bytes out=%d bytes", in_bytes, s_enc_out_buf_size);
        return ESP_FAIL;
    }

    esp_opus_dec_cfg_t dec_cfg = {
        .sample_rate = AUDIO_SAMPLE_RATE,
        .channel = ESP_AUDIO_MONO,
        .frame_duration = ESP_OPUS_DEC_FRAME_DURATION_60_MS,
        .self_delimited = false,
    };
    err = esp_opus_dec_open(&dec_cfg, sizeof(dec_cfg), &s_decoder);
    if (err != ESP_AUDIO_ERR_OK || s_decoder == nullptr) {
        ESP_LOGE(TAG, "Opus decoder open failed: %d", err);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Opus ready: uplink 16 kHz/60 ms (%d samples, %d byte buffer), downlink 24 kHz",
             s_enc_frame_samples, s_enc_out_buf_size);
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Capture path                                                              */
/* ------------------------------------------------------------------------- */

/* 24 kHz -> 16 kHz: every three input samples produce two output samples. */
static void downsample_24k_to_16k(const int16_t *in, int16_t *out, int out_count)
{
    for (int i = 0, k = 0; i < out_count / 2; ++i, k += 3) {
        out[2 * i] = in[k];
        out[2 * i + 1] = (int16_t)(((int32_t)in[k + 1] + (int32_t)in[k + 2]) / 2);
    }
}

static void encode_and_send(const int16_t *pcm, int samples)
{
    if (samples != s_enc_frame_samples) {
        return;
    }
    for (int i = 0; i < samples; ++i) {
        int v = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
        if (v > s_tx_peak) {
            s_tx_peak = v;
        }
    }
    esp_audio_enc_in_frame_t in_frame = {
        .buffer = (uint8_t *)pcm,
        .len = (uint32_t)(samples * sizeof(int16_t)),
    };
    esp_audio_enc_out_frame_t out_frame = {
        .buffer = s_enc_out,
        .len = sizeof(s_enc_out),
        .encoded_bytes = 0,
    };
    esp_audio_err_t ret = esp_opus_enc_process(s_encoder, &in_frame, &out_frame);
    if (ret == ESP_AUDIO_ERR_OK && out_frame.encoded_bytes > 0 && s_uplink_cb != nullptr) {
        s_tx_frames++;
        s_uplink_cb(s_enc_out, out_frame.encoded_bytes);
    } else if (ret != ESP_AUDIO_ERR_OK) {
        ESP_LOGW(TAG, "Opus encode failed: %d", (int)ret);
    }
}

static void vad_reset(void)
{
    s_vad_speech = false;
    s_vad_noise_rms = 180;
    s_vad_above = 0;
    s_vad_below = 0;
}

static void vad_process(const int16_t *pcm, int samples)
{
    uint64_t sum = 0;
    for (int i = 0; i < samples; ++i) {
        int32_t v = pcm[i];
        sum += (uint32_t)(v * v);
    }
    uint32_t rms = (uint32_t)sqrtf((float)sum / (float)samples);
    uint32_t threshold = s_vad_noise_rms * 4;
    if (threshold < 600) {
        threshold = 600;
    }

    if (rms > threshold) {
        if (s_vad_above < 100) {
            s_vad_above++;
        }
        s_vad_below = 0;
        if (!s_vad_speech && s_vad_above >= 2) {
            s_vad_speech = true;
        }
    } else {
        if (s_vad_below < 100) {
            s_vad_below++;
        }
        s_vad_above = 0;
        if (s_vad_speech && s_vad_below >= 14) { /* ~420 ms below threshold ends speech */
            s_vad_speech = false;
        }
        if (!s_vad_speech) {
            s_vad_noise_rms = (s_vad_noise_rms * 15 + rms) >> 4;
        }
    }
}

/* Reads 30 ms @ 24 kHz from the microphone and decimates it to 16 kHz. */
static bool capture_chunk_16k(void)
{
    int ret = ESP_CODEC_DEV_WRONG_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool can_read = s_codec_open && s_input_on;
    if (can_read) {
        s_io_active++;
    }
    xSemaphoreGive(s_lock);
    if (can_read) {
        ret = esp_codec_dev_read(s_codec_dev, s_cap_24k, sizeof(s_cap_24k));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_io_active--;
        xSemaphoreGive(s_lock);
    }
    if (ret != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Microphone read failed: %d", ret);
        vTaskDelay(pdMS_TO_TICKS(20));
        return false;
    }
    downsample_24k_to_16k(s_cap_24k, s_cap_16k_chunk, CAPTURE_CHUNK_16K);
    return true;
}

static void capture_task(void *arg)
{
    (void)arg;

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        int acc = 0;
        bool uplink = false;
        for (;;) {
            int mode = s_cap_mode;
            if (mode == CAP_OFF) {
                break;
            }
            if (!capture_chunk_16k()) {
                continue;
            }
            mode = s_cap_mode;
            if (mode == CAP_OFF) {
                break;
            }

            if (mode == CAP_WAKE) {
                if (!s_wake_fired && wake_word_feed(s_cap_16k_chunk, CAPTURE_CHUNK_16K)) {
                    s_wake_fired = true;
                    if (s_wake_cb != nullptr) {
                        s_wake_cb();
                    }
                }
                continue;
            }

            /* CAP_UPLINK */
            if (!uplink) {
                uplink = true;
                s_tx_frames = 0;
                s_tx_peak = 0;
                vad_reset();
            }
            vad_process(s_cap_16k_chunk, CAPTURE_CHUNK_16K);

            memcpy(s_cap_16k_acc + acc, s_cap_16k_chunk, CAPTURE_CHUNK_16K * sizeof(int16_t));
            acc += CAPTURE_CHUNK_16K;
            while (acc >= s_enc_frame_samples) {
                encode_and_send(s_cap_16k_acc, s_enc_frame_samples);
                int remaining = acc - s_enc_frame_samples;
                if (remaining > 0) {
                    memmove(s_cap_16k_acc, s_cap_16k_acc + s_enc_frame_samples,
                            (size_t)remaining * sizeof(int16_t));
                }
                acc = remaining;
                if (s_cap_mode != CAP_UPLINK) {
                    break;
                }
            }
        }

        if (uplink) {
            ESP_LOGI(TAG, "Uplink stopped: %u frames sent, PCM peak %d%s", (unsigned)s_tx_frames, s_tx_peak,
                     (s_tx_frames == 0 || s_tx_peak < 50) ? " (microphone looks silent)" : "");
        }
        s_vad_speech = false;
        xSemaphoreGive(s_capture_done);
    }
}

esp_err_t audio_wake_word_start(audio_wake_cb_t cb)
{
    if (!s_wake_available || s_capture_task == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cap_mode != CAP_OFF) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Standby owns the microphone, never the speaker. */
    audio_playback_abort();
    wake_word_reset();
    s_wake_cb = cb;
    s_wake_fired = false;
    xSemaphoreTake(s_capture_done, 0); /* drain a stale completion token, if any */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_uplink_cb = nullptr;
    s_input_on = true;
    apply_codec_state_locked();
    s_cap_mode = CAP_WAKE;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_capture_task);
    ESP_LOGI(TAG, "Wake word listening armed (\"%s\")", WAKE_WORD_TEXT);
    return ESP_OK;
}

void audio_wake_word_stop(void)
{
    if (s_cap_mode != CAP_WAKE) {
        return;
    }
    s_cap_mode = CAP_OFF;
    if (xSemaphoreTake(s_capture_done, pdMS_TO_TICKS(800)) != pdTRUE) {
        ESP_LOGW(TAG, "Wake word capture did not stop in time");
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_cap_mode == CAP_OFF) {
        s_input_on = false;
        s_wake_cb = nullptr;
        apply_codec_state_locked();
    }
    xSemaphoreGive(s_lock);
    s_wake_fired = false;
    /* The model is reset when standby is armed again in audio_wake_word_start(). */
}

bool audio_wake_word_available(void)
{
    return s_wake_available;
}

bool audio_vad_speech_active(void)
{
    return s_vad_speech;
}

esp_err_t audio_start_listening(audio_uplink_cb_t cb)
{
    if (s_capture_task == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_cap_mode != CAP_OFF) {
        ESP_LOGW(TAG, "audio_start_listening called while capture is active (mode=%d)", (int)s_cap_mode);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_capture_done, 0); /* drain a stale completion token, if any */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_uplink_cb = cb;
    s_input_on = true;
    apply_codec_state_locked();
    s_state = AUDIO_STATE_LISTENING;
    s_tx_frames = 0;
    s_tx_peak = 0;
    vad_reset();
    s_cap_mode = CAP_UPLINK;
    xSemaphoreGive(s_lock);
    xTaskNotifyGive(s_capture_task);
    return ESP_OK;
}

void audio_stop_listening(void)
{
    if (s_cap_mode != CAP_UPLINK) {
        return;
    }
    s_cap_mode = CAP_OFF;
    if (xSemaphoreTake(s_capture_done, pdMS_TO_TICKS(800)) != pdTRUE) {
        ESP_LOGW(TAG, "Capture task did not stop in time");
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_cap_mode == CAP_OFF) {
        s_input_on = false;
        apply_codec_state_locked();
        if (s_state == AUDIO_STATE_LISTENING) {
            s_state = AUDIO_STATE_IDLE;
        }
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------------- */
/* Playback path                                                             */
/* ------------------------------------------------------------------------- */

static void free_play_queue_locked(void)
{
    play_packet_t *p = s_play_head;
    while (p != nullptr) {
        play_packet_t *next = p->next;
        free(p);
        p = next;
    }
    s_play_head = nullptr;
    s_play_tail = nullptr;
    s_play_count = 0;
}

void audio_playback_begin(void)
{
    if (s_codec_dev == nullptr) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_play_generation++;
    free_play_queue_locked();
    s_play_ended = false;
    s_play_drained = false;
    s_play_busy = false;
    /* Cloud TTS always preempts local music playback. */
    s_local_active = false;
    s_tts_active = true;
    s_output_on = true;
    apply_codec_state_locked();
    if (s_decoder != nullptr) {
        esp_opus_dec_reset(s_decoder);
    }
    s_state = AUDIO_STATE_SPEAKING;
    xSemaphoreGive(s_lock);
}

bool audio_playback_push(const uint8_t *opus, size_t len)
{
    if (opus == nullptr || len == 0 || len > 4096) {
        return false;
    }
    play_packet_t *pkt = heap_caps_malloc(sizeof(play_packet_t) + len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (pkt == nullptr) {
        pkt = malloc(sizeof(play_packet_t) + len);
    }
    if (pkt == nullptr) {
        ESP_LOGW(TAG, "Out of memory for downlink packet (%u bytes)", (unsigned)len);
        return false;
    }
    pkt->next = nullptr;
    pkt->len = (uint16_t)len;
    memcpy(pkt->data, opus, len);

    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    pkt->generation = s_play_generation;
    if (s_play_drained && !s_output_on) {
        /* Audio arrived without a preceding tts start; begin playback on the fly. */
        s_play_ended = false;
        s_play_drained = false;
        s_local_active = false;
        s_tts_active = true;
        s_output_on = true;
        apply_codec_state_locked();
        s_state = AUDIO_STATE_SPEAKING;
    }
    if (s_play_count < PLAYBACK_MAX_PACKETS) {
        if (s_play_tail != nullptr) {
            s_play_tail->next = pkt;
        } else {
            s_play_head = pkt;
        }
        s_play_tail = pkt;
        s_play_count++;
        ok = true;
    } else {
        free(pkt);
        ESP_LOGW(TAG, "Downlink queue full; dropping frame");
    }
    xSemaphoreGive(s_lock);

    if (ok) {
        xSemaphoreGive(s_play_wake);
    }
    return ok;
}

void audio_playback_finish(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_play_ended = true;
    if (s_play_count == 0 && !s_play_busy) {
        s_play_drained = true;
    }
    xSemaphoreGive(s_lock);
    xSemaphoreGive(s_play_wake);
}

bool audio_playback_drained(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool drained = s_play_drained && s_play_count == 0 && !s_play_busy;
    xSemaphoreGive(s_lock);
    return drained;
}

void audio_playback_abort(void)
{
    if (s_codec_dev == nullptr) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_play_generation++;
    free_play_queue_locked();
    s_play_ended = true;
    s_play_drained = true;
    s_play_busy = false;
    s_tts_active = false;
    /* Keep the speaker on if local music still owns it. */
    s_output_on = s_local_active;
    apply_codec_state_locked();
    if (s_state == AUDIO_STATE_SPEAKING) {
        s_state = s_local_active ? AUDIO_STATE_PLAYING_MUSIC : AUDIO_STATE_IDLE;
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------------- */
/* Local music output path                                                   */
/* ------------------------------------------------------------------------- */

bool audio_music_begin(void)
{
    if (s_codec_dev == nullptr) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_tts_active) {
        xSemaphoreGive(s_lock);
        return false;
    }
    s_local_active = true;
    s_output_on = true;
    apply_codec_state_locked();
    bool ok = s_codec_open;
    if (ok) {
        s_state = AUDIO_STATE_PLAYING_MUSIC;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool audio_music_write(const int16_t *pcm, size_t samples)
{
    if (pcm == nullptr || samples == 0) {
        return false;
    }
    xSemaphoreTake(s_tx_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_local_active && s_output_on && s_codec_open && !s_tts_active;
    if (ok) {
        s_io_active++;
    }
    xSemaphoreGive(s_lock);
    if (ok) {
        int wr = esp_codec_dev_write(s_codec_dev, (void *)pcm, (int)(samples * sizeof(int16_t)));
        if (wr != ESP_CODEC_DEV_OK) {
            static int err_cnt;
            if ((err_cnt++ % 50) == 0) {
                ESP_LOGW(TAG, "Music write failed: %d", wr);
            }
            ok = false;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_io_active--;
        xSemaphoreGive(s_lock);
    }
    xSemaphoreGive(s_tx_lock);
    return ok;
}

void audio_music_end(void)
{
    if (s_codec_dev == nullptr) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_local_active = false;
    if (!s_tts_active) {
        s_output_on = false;
        apply_codec_state_locked();
        if (s_state == AUDIO_STATE_PLAYING_MUSIC) {
            s_state = AUDIO_STATE_IDLE;
        }
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------------- */
/* Speaker volume                                                            */
/* ------------------------------------------------------------------------- */

void audio_set_volume(int volume)
{
    if (volume < 0) {
        volume = 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_volume = volume;
    if (s_codec_open && s_codec_dev != nullptr) {
        esp_codec_dev_set_out_vol(s_codec_dev, s_volume);
    }
    xSemaphoreGive(s_lock);
}

int audio_get_volume(void)
{
    return s_volume;
}

static void playback_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(s_play_wake, portMAX_DELAY);

        for (;;) {
            xSemaphoreTake(s_tx_lock, portMAX_DELAY);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            play_packet_t *pkt = s_play_head;
            if (pkt == nullptr) {
                if (s_play_ended) {
                    s_play_drained = true;
                }
                xSemaphoreGive(s_lock);
                xSemaphoreGive(s_tx_lock);
                break;
            }
            s_play_head = pkt->next;
            if (s_play_head == nullptr) {
                s_play_tail = nullptr;
            }
            s_play_count--;

            if (pkt->generation != s_play_generation || s_decoder == nullptr || !s_output_on) {
                xSemaphoreGive(s_lock);
                xSemaphoreGive(s_tx_lock);
                free(pkt);
                continue;
            }

            s_play_busy = true;
            esp_audio_dec_in_raw_t raw = {
                .buffer = pkt->data,
                .len = pkt->len,
                .consumed = 0,
                .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE,
            };
            esp_audio_dec_out_frame_t out_frame = {
                .buffer = (uint8_t *)s_dec_pcm,
                .len = sizeof(s_dec_pcm),
                .needed_size = 0,
                .decoded_size = 0,
            };
            esp_audio_dec_info_t dec_info = {0};
            esp_audio_err_t ret = esp_opus_dec_decode(s_decoder, &raw, &out_frame, &dec_info);
            if (ret == ESP_AUDIO_ERR_OK && out_frame.decoded_size > 0 && s_codec_open) {
                s_io_active++;
                esp_codec_dev_write(s_codec_dev, s_dec_pcm, (int)out_frame.decoded_size);
                s_io_active--;
            } else if (ret != ESP_AUDIO_ERR_OK) {
                ESP_LOGW(TAG, "Opus decode failed: %d", (int)ret);
            }
            s_play_busy = false;
            xSemaphoreGive(s_lock);
            xSemaphoreGive(s_tx_lock);
            free(pkt);
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

esp_err_t audio_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_tx_lock = xSemaphoreCreateMutex();
    s_capture_done = xSemaphoreCreateBinary();
    s_play_wake = xSemaphoreCreateBinary();
    if (s_lock == nullptr || s_tx_lock == nullptr || s_capture_done == nullptr || s_play_wake == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    /* Keep the PA muted until playback is explicitly requested. */
    gpio_config_t pa_cfg = {
        .pin_bit_mask = 1ULL << AUDIO_PA_CTRL_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pa_cfg);
    gpio_set_level(AUDIO_PA_CTRL_GPIO, 0);

    esp_err_t err = init_codec();
    if (err != ESP_OK) {
        return err;
    }
    err = init_opus();
    if (err != ESP_OK) {
        return err;
    }

    /* Wake word is optional: if the model partition is missing the device still
     * works with the BOOT button. */
    if (wake_word_init() == ESP_OK) {
        s_wake_available = true;
    } else {
        s_wake_available = false;
        ESP_LOGW(TAG, "Wake word engine unavailable; use the BOOT button to talk");
    }

    /* esp_audio_codec requires ~40 KB for encoder tasks and ~20 KB for decoder
     * tasks (see its README); the CELT encoder alone overflows anything smaller. */
    BaseType_t ok = xTaskCreate(capture_task, "audio_capture", 40960, nullptr, 8, &s_capture_task);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    ok = xTaskCreate(playback_task, "audio_playback", 24576, nullptr, 7, &s_play_task);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void audio_shutdown(void)
{
    audio_stop_listening();
    audio_playback_abort();
}

audio_state_t audio_get_state(void)
{
    return s_state;
}
