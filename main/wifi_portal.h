#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

/*
 * Starts networking.
 *  - Saved credentials: joins the access point (up to 20 s). On success the web
 *    dashboard is started on the station IP and true is returned.
 *  - No credentials / join failure: starts the open JARVIS-XXXX captive portal
 *    at http://192.168.4.1 and returns false. Saving credentials from the portal
 *    reboots the board.
 */
bool wifi_portal_start(void);

bool wifi_portal_is_config_mode(void);
bool wifi_portal_is_connected(void);
const char *wifi_portal_get_ap_ssid(void);
const char *wifi_portal_get_ip(void);
const char *wifi_portal_get_ssid(void);
int wifi_portal_get_rssi(void);

/* Clears saved credentials and reboots into the captive portal. */
void wifi_portal_forget_and_restart(void);

/* Persist credentials and reboot (called by the HTTP API). */
esp_err_t wifi_portal_save_and_restart(const char *ssid, const char *password);
