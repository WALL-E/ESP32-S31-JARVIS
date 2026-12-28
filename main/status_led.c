#include "status_led.h"
#include "app_util.h"
#include "board_config.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

static const char *TAG = "status_led";

/* Global brightness scale for every mode (0..255 PWM value = color * level * scale). */
#define LED_BRIGHTNESS_SCALE 24.0f
#define LED_FRAME_MS          40
#define LED_TASK_STACK        3072
#define LED_TASK_PRIORITY     2
#define LED_RMT_RESOLUTION_HZ (10 * 1000 * 1000)

/* Pulse applied to the SPEAKING mode color. */
#define SPEAK_PULSE_BASE 0.55f
#define SPEAK_PULSE_AMP  0.45f
#define SPEAK_PULSE_RATE 0.2f
#define SPEAK_BLUE_BASE  0.75f
#define SPEAK_BLUE_DIP   0.4f

typedef enum {
    LED_EFFECT_OFF = 0,
    LED_EFFECT_STEADY,   /* fixed level */
    LED_EFFECT_BREATH,   /* sine between level and max_level */
    LED_EFFECT_BLINK,    /* max_level for on_ticks, dim_level otherwise */
    LED_EFFECT_SPEAKING, /* color pulse */
} led_effect_t;

/* One descriptor per led_mode_t; keeps colors and animation timings in one
 * place instead of a large switch in the render task. */
typedef struct {
    led_effect_t effect;
    float r, g, b;        /* base color components (0..1) */
    float level;          /* STEADY: fixed level; BREATH: lowest level */
    float max_level;      /* BREATH: highest level; BLINK: lit level */
    float phase_step;     /* BREATH: radians advanced per frame */
    float dim_level;      /* BLINK: level during off frames */
    uint8_t on_ticks;     /* BLINK: lit duration in frames */
    uint8_t period_ticks; /* BLINK: cycle length in frames */
} led_pattern_t;

static const led_pattern_t k_patterns[] = {
    [LED_MODE_OFF] = {
        .effect = LED_EFFECT_OFF,
    },
    [LED_MODE_WIFI_CONFIG] = {
        .effect = LED_EFFECT_BREATH, .r = 0.05f, .g = 0.32f, .b = 1.0f,
        .level = 0.15f, .max_level = 1.0f, .phase_step = 0.07f,
    },
    [LED_MODE_PROVISIONING] = {
        .effect = LED_EFFECT_BLINK, .r = 0.0f, .g = 0.75f, .b = 0.85f,
        .max_level = 1.0f, .dim_level = 0.04f, .on_ticks = 3, .period_ticks = 14,
    },
    [LED_MODE_ACTIVATION] = {
        .effect = LED_EFFECT_BLINK, .r = 1.0f, .g = 0.55f, .b = 0.0f,
        .max_level = 1.0f, .dim_level = 0.06f, .on_ticks = 5, .period_ticks = 10,
    },
    [LED_MODE_READY] = {
        .effect = LED_EFFECT_STEADY, .r = 0.0f, .g = 1.0f, .b = 0.25f,
        .level = 0.30f,
    },
    [LED_MODE_CONNECTING] = {
        .effect = LED_EFFECT_BLINK, .r = 0.05f, .g = 0.35f, .b = 1.0f,
        .max_level = 1.0f, .dim_level = 0.08f, .on_ticks = 2, .period_ticks = 4,
    },
    [LED_MODE_LISTENING] = {
        .effect = LED_EFFECT_STEADY, .r = 0.0f, .g = 0.55f, .b = 1.0f,
        .level = 1.0f,
    },
    [LED_MODE_THINKING] = {
        .effect = LED_EFFECT_BREATH, .r = 0.65f, .g = 0.15f, .b = 1.0f,
        .level = 0.2f, .max_level = 1.0f, .phase_step = 0.12f,
    },
    [LED_MODE_SPEAKING] = {
        .effect = LED_EFFECT_SPEAKING, .r = 0.0f, .g = 1.0f, .b = 0.75f,
    },
    [LED_MODE_ERROR] = {
        .effect = LED_EFFECT_BLINK, .r = 1.0f, .g = 0.0f, .b = 0.05f,
        .max_level = 1.0f, .dim_level = 0.02f, .on_ticks = 4, .period_ticks = 8,
    },
};

static led_strip_handle_t s_strip;
static volatile led_mode_t s_mode = LED_MODE_OFF;

static const led_pattern_t *pattern_for(led_mode_t mode)
{
    if ((unsigned)mode < ARRAY_LEN(k_patterns)) {
        return &k_patterns[mode];
    }
    return &k_patterns[LED_MODE_OFF];
}

/* Computes the final (pre-scale) color for a pattern at animation tick. */
static void pattern_color(const led_pattern_t *pat, uint32_t tick, float *r, float *g, float *b)
{
    float level = 0.0f;
    float cr = pat->r;
    float cg = pat->g;
    float cb = pat->b;

    switch (pat->effect) {
    case LED_EFFECT_STEADY:
        level = pat->level;
        break;
    case LED_EFFECT_BREATH:
        level = pat->level + (pat->max_level - pat->level) *
                                 (0.5f + 0.5f * sinf(tick * pat->phase_step));
        break;
    case LED_EFFECT_BLINK:
        level = (tick % pat->period_ticks < pat->on_ticks) ? pat->max_level : pat->dim_level;
        break;
    case LED_EFFECT_SPEAKING: {
        float pulse = SPEAK_PULSE_BASE + SPEAK_PULSE_AMP * sinf(tick * SPEAK_PULSE_RATE);
        level = 1.0f;
        cr = 0.0f * pulse;
        cg = 1.0f * pulse;
        cb = SPEAK_BLUE_BASE * (1.0f - SPEAK_BLUE_DIP * pulse);
        break;
    }
    case LED_EFFECT_OFF:
    default:
        level = 0.0f;
        break;
    }

    *r = cr * level;
    *g = cg * level;
    *b = cb * level;
}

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
        float r, g, b;
        pattern_color(pattern_for(s_mode), tick, &r, &g, &b);
        write_led((uint8_t)(r * LED_BRIGHTNESS_SCALE),
                  (uint8_t)(g * LED_BRIGHTNESS_SCALE),
                  (uint8_t)(b * LED_BRIGHTNESS_SCALE));
        tick++;
        vTaskDelay(pdMS_TO_TICKS(LED_FRAME_MS));
    }
}

void status_led_init(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = STATUS_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags.invert_out = false, /* board drives WS2812 DIN directly from GPIO60 */
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = LED_RMT_RESOLUTION_HZ,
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
    xTaskCreate(led_task, "status_led", LED_TASK_STACK, nullptr, LED_TASK_PRIORITY, nullptr);
}

void status_led_set_mode(led_mode_t mode)
{
    s_mode = mode;
}
