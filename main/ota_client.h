#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* xiaozhi cloud bootstrap: POSTs the device description to the OTA endpoint
 * and parses either the WebSocket session config or an activation request.
 * Also runs the activate polling loop while the device is unbound. */

typedef struct {
    char mac[18];             /* "aa:bb:cc:dd:ee:ff" */
    char uuid[37];            /* client UUID stored in NVS */
    const char *user_agent;   /* e.g. "esp32-s31-jarvis/1.0.0" */
    uint32_t flash_size;
    const char *wifi_ssid;
    int wifi_rssi;
    const char *wifi_ip;
} ota_device_info_t;

typedef struct {
    char url[160];
    char token[200];
    int protocol_version;
} ota_ws_info_t;

typedef enum {
    OTA_FETCH_READY = 0,     /* ws_out is filled in */
    OTA_FETCH_ACTIVATION,    /* act_code / act_message are filled in */
    OTA_FETCH_ERROR,         /* err holds a user-facing reason; retry later */
} ota_fetch_result_t;

/* Performs one OTA request. Buffer parameters may be NULL when not needed;
 * outputs are always NUL-terminated when a non-zero size is supplied. */
ota_fetch_result_t ota_client_fetch(const ota_device_info_t *dev,
                                    const char *ota_url,
                                    ota_ws_info_t *ws_out,
                                    char *act_code, size_t act_code_size,
                                    char *act_message, size_t act_message_size,
                                    char *err, size_t err_size);

/* Polls the activate endpoint (10 attempts, 3 s apart). Returns true once the
 * cloud reports HTTP 200 (device bound to a xiaozhi account). */
bool ota_client_wait_activation(const ota_device_info_t *dev, const char *ota_url);
