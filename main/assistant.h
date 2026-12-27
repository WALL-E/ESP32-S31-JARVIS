#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    ASSISTANT_STATE_BOOT = 0,
    ASSISTANT_STATE_WIFI_CONFIG,
    ASSISTANT_STATE_PROVISIONING,
    ASSISTANT_STATE_ACTIVATION,
    ASSISTANT_STATE_READY,
    ASSISTANT_STATE_CONNECTING,
    ASSISTANT_STATE_LISTENING,
    ASSISTANT_STATE_THINKING,
    ASSISTANT_STATE_SPEAKING,
    ASSISTANT_STATE_ERROR,
} assistant_state_t;

typedef struct {
    assistant_state_t state;
    bool config_mode;
    bool ws_connected;
    int rssi;
    uint32_t free_heap;
    uint32_t min_free_heap;
    char state_text[24];
    char device_name[32];
    char ap_ssid[40];
    char fw_version[24];
    char wifi_ssid[33];
    char ip[16];
    char ws_url[160];
    char activation_code[16];
    char activation_message[160];
    char last_user_text[512];
    char last_assistant_text[1024];
    char last_error[192];
} assistant_status_t;

/* Initializes status bookkeeping. Safe to call before Wi-Fi or audio. */
void assistant_init(void);

/* Starts the button watcher and the cloud/voice state machine (STA mode only). */
void assistant_start(void);

/* Thread-safe snapshot for the web dashboard. */
void assistant_get_status(assistant_status_t *out);

/* Used by the network layer to report config mode / boot state. */
void assistant_set_state(assistant_state_t state, const char *error);
