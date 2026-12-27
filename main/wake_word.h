#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/* WakeNet10 wake word "你好小智" (Chinese). The matching model must be
 * selected in menuconfig (CONFIG_SR_WN_WN10_NIHAOXIAOZHI) so that it is packed
 * into the "model" partition by esp-sr. */
#define WAKE_WORD_MODEL_NAME  "wn10_nihaoxiaozhi"
#define WAKE_WORD_TEXT        "你好小智"

/* Loads the wake word model from the model partition. Call once at boot. */
esp_err_t wake_word_init(void);

/* True when the model was loaded successfully. */
bool wake_word_available(void);

/* Feeds 16 kHz mono PCM (any length). Returns true when the wake word fires. */
bool wake_word_feed(const int16_t *pcm, int samples);

/* Clears the internal frame buffer and model state. */
void wake_word_reset(void);
