#include "wake_word.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_wn_iface.h"
#include "esp_wn_models.h"
#include "model_path.h"

static const char *TAG = "wake_word";

static const esp_wn_iface_t *s_iface;
static model_iface_data_t *s_model;
static srmodel_list_t *s_models;
static int16_t *s_chunk;
static int s_chunk_samples;
static int s_chunk_fill;

esp_err_t wake_word_init(void)
{
    if (s_model != NULL) {
        return ESP_OK;
    }

    /* Mount the "model" partition and register every model packed in it.
     * The list must stay alive for as long as a model instance is in use. */
    if (s_models == NULL) {
        s_models = esp_srmodel_init("model");
        if (s_models == NULL || s_models->num <= 0) {
            ESP_LOGE(TAG, "No speech models found in the \"model\" partition (flash srmodels.bin)");
            return ESP_ERR_NOT_FOUND;
        }
        ESP_LOGI(TAG, "Loaded %d model(s) from \"model\" partition", s_models->num);
    }
    if (esp_srmodel_exists(s_models, (char *)WAKE_WORD_MODEL_NAME) < 0) {
        ESP_LOGE(TAG, "Model %s is not packed in the \"model\" partition", WAKE_WORD_MODEL_NAME);
        return ESP_ERR_NOT_FOUND;
    }

    const esp_wn_iface_t *iface = esp_wn_handle_from_name(WAKE_WORD_MODEL_NAME);
    if (iface == NULL || iface->create == NULL || iface->detect == NULL) {
        ESP_LOGE(TAG, "WakeNet engine for %s is not linked", WAKE_WORD_MODEL_NAME);
        return ESP_ERR_NOT_FOUND;
    }

    /* DET_MODE_95 loads the model into PSRAM and gives the higher recall mode,
     * which is what an always-on assistant wants. */
    model_iface_data_t *model = iface->create(WAKE_WORD_MODEL_NAME, DET_MODE_95);
    if (model == NULL) {
        ESP_LOGE(TAG, "Failed to create wake word model %s (is the model partition flashed?)",
                 WAKE_WORD_MODEL_NAME);
        return ESP_FAIL;
    }

    int chunk = iface->get_samp_chunksize(model);
    int rate = iface->get_samp_rate(model);
    int channels = iface->get_channel_num != NULL ? iface->get_channel_num(model) : 1;
    if (rate != 16000 || channels != 1 || chunk <= 0 || chunk > 1600) {
        ESP_LOGE(TAG, "Unexpected wake word model parameters: rate=%d channels=%d chunk=%d",
                 rate, channels, chunk);
        iface->destroy(model);
        return ESP_FAIL;
    }

    s_chunk = calloc((size_t)chunk, sizeof(int16_t));
    if (s_chunk == NULL) {
        iface->destroy(model);
        return ESP_ERR_NO_MEM;
    }
    s_chunk_samples = chunk;
    s_chunk_fill = 0;
    s_iface = iface;
    s_model = model;

    char *word = NULL;
    if (iface->get_word_num != NULL && iface->get_word_num(model) > 0 && iface->get_word_name != NULL) {
        word = iface->get_word_name(model, 1);
    }
    ESP_LOGI(TAG, "Wake word \"%s\" ready: model=%s, %d-sample frames @ %d Hz, word=%s",
             WAKE_WORD_TEXT, WAKE_WORD_MODEL_NAME, chunk, rate, word != NULL ? word : "?");
    return ESP_OK;
}

bool wake_word_available(void)
{
    return s_model != NULL;
}

bool wake_word_feed(const int16_t *pcm, int samples)
{
    if (s_model == NULL || pcm == NULL || samples <= 0) {
        return false;
    }

    bool detected = false;
    int offset = 0;
    while (offset < samples) {
        int space = s_chunk_samples - s_chunk_fill;
        int take = samples - offset;
        if (take > space) {
            take = space;
        }
        memcpy(s_chunk + s_chunk_fill, pcm + offset, (size_t)take * sizeof(int16_t));
        s_chunk_fill += take;
        offset += take;

        if (s_chunk_fill == s_chunk_samples) {
            wakenet_state_t r = s_iface->detect(s_model, s_chunk);
            s_chunk_fill = 0;
            if (r != WAKENET_NO_DETECT) {
                ESP_LOGI(TAG, "Wake word detected (detect=%d)", (int)r);
                detected = true;
            }
        }
    }
    return detected;
}

void wake_word_reset(void)
{
    /* WakeNet9l's clean() crashes (null deref in dl_convq_queue_bzero), even
     * after detect() has run. Recreate the model instance instead; it is only
     * done when re-arming standby, so the cost is negligible. */
    if (s_model != NULL && s_iface != NULL && s_iface->destroy != NULL && s_iface->create != NULL) {
        s_iface->destroy(s_model);
        s_model = s_iface->create(WAKE_WORD_MODEL_NAME, DET_MODE_95);
        if (s_model == NULL) {
            ESP_LOGE(TAG, "Failed to recreate wake word model %s", WAKE_WORD_MODEL_NAME);
        }
    }
    s_chunk_fill = 0;
}
