#pragma once

#include "driver/gpio.h"

/* ESP32-S31-Function-CoreBoard-1 (ESP32-S31-WROOM-3) */
#define BOARD_NAME              "ESP32-S31-JARVIS"
#define BOARD_TYPE              "esp32-s31-function-coreboard-1"

/* ES8311 audio codec (I2C + I2S) and NS4150B speaker amplifier */
#define AUDIO_I2C_SDA_GPIO      GPIO_NUM_51
#define AUDIO_I2C_SCL_GPIO      GPIO_NUM_50
#define AUDIO_I2S_MCLK_GPIO     GPIO_NUM_52
#define AUDIO_I2S_BCLK_GPIO     GPIO_NUM_53
#define AUDIO_I2S_DIN_GPIO      GPIO_NUM_54  /* ES8311 ASDOUT -> ESP32 (microphone) */
#define AUDIO_I2S_WS_GPIO       GPIO_NUM_55
#define AUDIO_I2S_DOUT_GPIO     GPIO_NUM_56  /* ESP32 -> ES8311 DSDIN (speaker) */
#define AUDIO_PA_CTRL_GPIO      GPIO_NUM_57  /* NS4150B CTRL, active high */

/* On-board WS2812 (driven through an inverting NMOS) and BOOT key */
#define STATUS_LED_GPIO         GPIO_NUM_60
#define BOOT_BUTTON_GPIO        GPIO_NUM_61

/* Codec runs at 24 kHz. Uplink is 24 kHz -> 16 kHz -> Opus; downlink is Opus -> 24 kHz. */
#define AUDIO_SAMPLE_RATE       24000
#define UPLINK_SAMPLE_RATE      16000
#define OPUS_FRAME_DURATION_MS  60
#define OPUS_CHANNELS           1
