idf_component_register(
    SRCS
        "main.c"
        "wifi_portal.c"
        "audio.c"
        "wake_word.c"
        "status_led.c"
        "assistant.c"
        "ota_client.c"
        "local_cmd.c"
        "web_ui.c"
        "usb_storage.c"
        "music_player.c"
        "music_intent.c"
        "mcp_server.c"
        "pcm_utils.c"
        "vad.c"
    INCLUDE_DIRS "."
    EMBED_TXTFILES "web/index.html"
    REQUIRES
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        esp_http_client
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        nvs_flash
        mbedtls
        cjson
        lwip
        app_update
        spi_flash
        esp_app_format
        esp_timer
        fatfs
        espressif__esp-sr
)

# Register the extra element-wise kernels needed by WakeNet10 when esp-dl
# operator stripping is enabled (CONFIG_ESPDL_COMPILE_STRIP).
idf_build_get_property(build_components BUILD_COMPONENTS)
if("espressif__esp-dl" IN_LIST build_components)
    idf_component_get_property(espdl_dir espressif__esp-dl COMPONENT_DIR)
elseif("esp-dl" IN_LIST build_components)
    idf_component_get_property(espdl_dir esp-dl COMPONENT_DIR)
endif()
if(espdl_dir AND EXISTS "${espdl_dir}/cmake/strip.cmake")
    include(${espdl_dir}/cmake/strip.cmake)
    esp_dl_strip_add("${CMAKE_CURRENT_LIST_DIR}/esp_dl_strip_req.yml")
endif()
