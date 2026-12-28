#include "status_led.h"
#include "board_config.h"

#include <math.h>
#include <stdlib.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "status_led";

static led_strip_handle_t s_strip;
static volatile led_mode_t s_mode = LED_MODE_OFF;

static void write_led(uint8_t r, uint8_t g, uint8_t b)
{
    if (s_strip == nullptr) {
        return;
    }
    led_strip_set_pixel(s_strip, 0, r, g, b);
    led_strip_refresh(s_strip);
}

static void led_task(void *arg)
{
    (void)arg;
    uint32_t tick = 0;
    for (;;) {
        const led_mode_t mode = s_mode;
        float level = 0.0f;
        float r = 0, g = 0, b = 0;

        switch (mode) {
        case LED_MODE_WIFI_CONFIG:
            level = 0.15f + 0.85f * (0.5f + 0.5f * sinf(tick * 0.07f));
            r = 0.05f; g = 0.32f; b = 1.0f;
            break;
        case LED_MODE_PROVISIONING:
            level = (tick % 14 < 3) ? 1.0f : 0.04f;
            r = 0.0f; g = 0.75f; b = 0.85f;
            break;
        case LED_MODE_ACTIVATION:
            /* Not activated yet: white breathing. */
            level = 0.15f + 0.85f * (0.5f + 0.5f * sinf(tick * 0.07f));
            r = 1.0f; g = 1.0f; b = 1.0f;
            break;
        case LED_MODE_READY:
            /* Activated and idle: green breathing. */
            level = 0.15f + 0.85f * (0.5f + 0.5f * sinf(tick * 0.07f));
            r = 0.0f; g = 1.0f; b = 0.25f;
            break;
        case LED_MODE_CONNECTING:
            level = (tick % 4 < 2) ? 1.0f : 0.08f;
            r = 0.05f; g = 0.35f; b = 1.0f;
            break;
        case LED_MODE_LISTENING:
            level = 1.0f;
            r = 0.0f; g = 0.55f; b = 1.0f;
            break;
        case LED_MODE_THINKING:
            level = 0.2f + 0.8f * (0.5f + 0.5f * sinf(tick * 0.12f));
            r = 0.65f; g = 0.15f; b = 1.0f;
            break;
        case LED_MODE_SPEAKING: {
            float pulse = 0.55f + 0.45f * sinf(tick * 0.2f);
            level = 1.0f;
            r = 0.0f * pulse; g = 1.0f * pulse; b = 0.75f * (1.0f - 0.4f * pulse);
            break;
        }
        case LED_MODE_ERROR:
            level = (tick % 8 < 4) ? 1.0f : 0.02f;
            r = 1.0f; g = 0.0f; b = 0.05f;
            break;
        case LED_MODE_OFF:
        default:
            level = 0.0f;
            break;
        }

        write_led((uint8_t)(r * level * 64.0f),
                  (uint8_t)(g * level * 64.0f),
                  (uint8_t)(b * level * 64.0f));
        tick++;
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

void status_led_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = STATUS_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = true, /* on-board NMOS Q1 inverts GPIO60 before the WS2812 DIN pin */
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 0,
        .flags.with_dma = false,
    };

    esp_err_t err = led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WS2812 init failed (%s); status LED disabled", esp_err_to_name(err));
        s_strip = nullptr;
        return;
    }
    led_strip_clear(s_strip);
    xTaskCreate(led_task, "status_led", 3072, nullptr, 2, nullptr);
}

void status_led_set_mode(led_mode_t mode)
{
    s_mode = mode;
}
