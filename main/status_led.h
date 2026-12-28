#pragma once

typedef enum {
    LED_MODE_OFF = 0,
    LED_MODE_WIFI_CONFIG,   /* blue breathing */
    LED_MODE_PROVISIONING,  /* cyan slow blink */
    LED_MODE_ACTIVATION,    /* white breathing (device not activated) */
    LED_MODE_READY,         /* green breathing (activated, idle) */
    LED_MODE_CONNECTING,    /* blue fast blink */
    LED_MODE_LISTENING,     /* blue solid */
    LED_MODE_THINKING,      /* violet breathing */
    LED_MODE_SPEAKING,      /* cyan/green pulse */
    LED_MODE_ERROR,         /* red blink */
} led_mode_t;

void status_led_init(void);
void status_led_set_mode(led_mode_t mode);
