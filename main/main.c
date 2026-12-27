#include <stdio.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "nvs_flash.h"

#include "assistant.h"
#include "audio.h"
#include "mcp_server.h"
#include "music_player.h"
#include "status_led.h"
#include "usb_storage.h"
#include "wifi_portal.h"

static const char *TAG = "jarvis";

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    status_led_init();
    assistant_init();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    ESP_ERROR_CHECK(audio_init());

    /* Local music from a FAT32 U disk in the USB Host port. The player
     * registers its mount callback before the USB host task starts. */
    music_player_init();
    mcp_server_init();
    usb_storage_init();

    ESP_LOGI(TAG, "ESP32-S31 JARVIS voice assistant starting");
    if (!wifi_portal_start()) {
        ESP_LOGI(TAG, "Wi-Fi is not configured yet; captive portal is active");
        return;
    }

    assistant_start();
}
