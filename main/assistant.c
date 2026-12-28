#include "assistant.h"
#include "app_util.h"
#include "audio.h"
#include "board_config.h"
#include "local_cmd.h"
#include "mcp_server.h"
#include "music_player.h"
#include "ota_client.h"
#include "prompt_sound.h"
#include "status_led.h"
#include "wake_word.h"
#include "wifi_portal.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>

#include "cJSON.h"
#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sdkconfig.h"

static const char *TAG = "assistant";

#define APP_USER_AGENT_PREFIX   "esp32-s31-jarvis"
#define WS_EVT_CONNECTED        BIT0
#define WS_EVT_HELLO            BIT1
#define WS_EVT_CLOSED           BIT2
#define WS_EVT_ERROR            BIT3

#define EVENT_BUTTON            1
#define EVENT_WAKE_WORD         2
#define EVENT_LOCAL_CMD         3

/* Continuous conversation window after a reply before falling back to wake word. */
#define FOLLOWUP_TIMEOUT_US     ((int64_t)CONFIG_JARVIS_FOLLOWUP_TIMEOUT_SEC * 1000000)
/* When the user did speak but the cloud stays silent, give it this long. */
#define FOLLOWUP_REPLY_TIMEOUT_US   25000000
/* Safety net for a cloud that never answers a finished utterance. */
#define THINKING_TIMEOUT_US         25000000LL

#define WS_TEXT_MAX             8192
#define WS_RX_OPUS_MAX          2048

#define WS_TEXT_TIMEOUT_MS      3000
#define WS_BINARY_TIMEOUT_MS    1000
#define WS_CLOSE_TIMEOUT_MS     300
#define WS_CONNECT_TIMEOUT_MS   12000
#define WS_CLIENT_BUFFER_SIZE   8192
#define WS_CLIENT_TASK_STACK    8192
#define WS_CLIENT_TASK_PRIO     5
#define WS_NETWORK_TIMEOUT_MS   10000
#define WS_RECONNECT_TIMEOUT_MS 5000
#define WS_PING_INTERVAL_SEC    10
#define WS_PINGPONG_TIMEOUT_SEC 25

#define PROMPT_DRAIN_TIMEOUT_US 2000000
#define PROMPT_DRAIN_POLL_MS    20
#define FOLLOWUP_DRAIN_DELAY_MS 180

#define BOOT_POLL_MS            10
#define BOOT_DEBOUNCE_SAMPLES   2
#define BOOT_SHORT_PRESS_MIN_US 40000
#define BOOT_LONG_PRESS_RESET_US 10000000
#define BOOT_RESET_SETTLE_MS    1500

typedef struct __attribute__((packed)) {
    uint16_t version;
    uint16_t type;
    uint32_t reserved;
    uint32_t timestamp;
    uint32_t payload_size;
} binary_protocol2_t;

typedef struct __attribute__((packed)) {
    uint8_t type;
    uint8_t reserved;
    uint16_t payload_size;
} binary_protocol3_t;

/* ------------------------------------------------------------------------- */
/* Shared status                                                             */
/* ------------------------------------------------------------------------- */

static assistant_status_t s_st;
static SemaphoreHandle_t s_lock;
static QueueHandle_t s_evt_q;

/* Device identity */
static char s_mac_str[18];
static char s_uuid[37];
static uint32_t s_flash_size;

/* Cloud bootstrap result */
static char s_ws_url[160];
static char s_ws_token[200];
static int s_ws_protocol_version = 1;

/* WebSocket client */
static esp_websocket_client_handle_t s_ws;
static EventGroupHandle_t s_ws_events;
static char s_ws_headers[512];
static char s_user_agent[64];
static volatile bool s_ws_connected;
static char s_session_id[80];
static char s_ws_text[WS_TEXT_MAX];
static int s_ws_text_len;
static char s_reply_buffer[1024];
static uint32_t s_audio_start_ms;

/* Conversation flags (guarded by s_lock where they cross tasks) */
static volatile bool s_tts_accepting;
static volatile bool s_tts_finished;
static int64_t s_thinking_since_us;

/* Wake word / continuous conversation state (supervisor task only) */
static bool s_wake_armed;
static bool s_listen_auto;
static int64_t s_listen_since_us;
static int64_t s_last_voice_us;
static bool s_listen_heard_speech;

/* Event queued for the supervisor task. Local commands carry their payload
 * inline instead of sharing a lock-protected global. */
typedef struct {
    uint8_t type;
    local_cmd_t cmd;
} assistant_event_t;

/* Machine-readable state name (web UI maps it to localized titles) and the
 * matching status LED mode, indexed by assistant_state_t. */
typedef struct {
    const char *text;
    led_mode_t led;
} state_desc_t;

static const state_desc_t k_state_desc[] = {
    [ASSISTANT_STATE_BOOT] = {"BOOT", LED_MODE_CONNECTING},
    [ASSISTANT_STATE_WIFI_CONFIG] = {"WIFI_CONFIG", LED_MODE_WIFI_CONFIG},
    [ASSISTANT_STATE_PROVISIONING] = {"PROVISIONING", LED_MODE_PROVISIONING},
    [ASSISTANT_STATE_ACTIVATION] = {"ACTIVATION", LED_MODE_ACTIVATION},
    [ASSISTANT_STATE_READY] = {"READY", LED_MODE_READY},
    [ASSISTANT_STATE_CONNECTING] = {"CONNECTING", LED_MODE_CONNECTING},
    [ASSISTANT_STATE_LISTENING] = {"LISTENING", LED_MODE_LISTENING},
    [ASSISTANT_STATE_THINKING] = {"THINKING", LED_MODE_THINKING},
    [ASSISTANT_STATE_SPEAKING] = {"SPEAKING", LED_MODE_SPEAKING},
    [ASSISTANT_STATE_ERROR] = {"ERROR", LED_MODE_ERROR},
};

static const state_desc_t *state_desc(assistant_state_t state)
{
    if ((unsigned)state < ARRAY_LEN(k_state_desc) && k_state_desc[state].text != NULL) {
        return &k_state_desc[state];
    }
    return NULL;
}

static const char *state_to_text(assistant_state_t state)
{
    const state_desc_t *desc = state_desc(state);
    return desc != NULL ? desc->text : "READY";
}

static led_mode_t state_to_led(assistant_state_t state)
{
    const state_desc_t *desc = state_desc(state);
    return desc != NULL ? desc->led : LED_MODE_CONNECTING;
}

/* s_lock must be held. */
static void apply_state_locked(assistant_state_t state, const char *error)
{
    s_st.state = state;
    strlcpy(s_st.state_text, state_to_text(state), sizeof(s_st.state_text));
    if (error != NULL && error[0] != '\0') {
        strlcpy(s_st.last_error, error, sizeof(s_st.last_error));
    } else if (state != ASSISTANT_STATE_ERROR) {
        s_st.last_error[0] = '\0';
    }
    status_led_set_mode(state_to_led(state));
}

/* Must be called with s_lock held. */
static void clear_tts_flags_locked(void)
{
    s_tts_accepting = false;
    s_tts_finished = false;
}

void assistant_set_state(assistant_state_t state, const char *error)
{
    if (s_lock == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply_state_locked(state, error);
    xSemaphoreGive(s_lock);
}

static void set_status_error(const char *fmt, ...)
{
    char buf[192];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_st.last_error, buf, sizeof(s_st.last_error));
    xSemaphoreGive(s_lock);
}

static void set_activation_fields(const char *code, const char *message)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (code != NULL) {
        strlcpy(s_st.activation_code, code, sizeof(s_st.activation_code));
        strlcpy(s_st.activation_message, message != NULL ? message : "", sizeof(s_st.activation_message));
    } else {
        s_st.activation_code[0] = '\0';
        s_st.activation_message[0] = '\0';
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------------- */
/* Identity                                                                  */
/* ------------------------------------------------------------------------- */

static void init_identity(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_mac_str, sizeof(s_mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    nvs_handle_t nvs;
    if (nvs_open("jarvis", NVS_READWRITE, &nvs) == ESP_OK) {
        size_t len = sizeof(s_uuid);
        esp_err_t err = nvs_get_str(nvs, "client_id", s_uuid, &len);
        if (err != ESP_OK || strlen(s_uuid) != 36) {
            uint8_t rnd[16];
            esp_fill_random(rnd, sizeof(rnd));
            rnd[6] = (uint8_t)((rnd[6] & 0x0F) | 0x40); /* UUID version 4 */
            rnd[8] = (uint8_t)((rnd[8] & 0x3F) | 0x80); /* RFC 4122 variant */
            snprintf(s_uuid, sizeof(s_uuid),
                     "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                     rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7],
                     rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
            nvs_set_str(nvs, "client_id", s_uuid);
            nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (s_uuid[0] == '\0') {
        strlcpy(s_uuid, "00000000-0000-4000-8000-000000000000", sizeof(s_uuid));
    }
    esp_flash_get_size(NULL, &s_flash_size);
}

void assistant_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    memset(&s_st, 0, sizeof(s_st));
    s_st.state = ASSISTANT_STATE_BOOT;
    strlcpy(s_st.state_text, state_to_text(ASSISTANT_STATE_BOOT), sizeof(s_st.state_text));

    const esp_app_desc_t *desc = esp_app_get_description();
    strlcpy(s_st.fw_version, desc->version, sizeof(s_st.fw_version));
    snprintf(s_user_agent, sizeof(s_user_agent), "%s/%s", APP_USER_AGENT_PREFIX, desc->version);
    strlcpy(s_st.device_name, BOARD_NAME, sizeof(s_st.device_name));
    strlcpy(s_st.ap_ssid, wifi_portal_get_ap_ssid(), sizeof(s_st.ap_ssid));
    strlcpy(s_st.ws_url, "", sizeof(s_st.ws_url));

    s_ws_events = xEventGroupCreate();
    init_identity();
    ESP_LOGI(TAG, "Device %s, MAC %s, client UUID %s, firmware %s",
             BOARD_NAME, s_mac_str, s_uuid, s_st.fw_version);
}

void assistant_get_status(assistant_status_t *out)
{
    if (out == NULL) {
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_st;
    xSemaphoreGive(s_lock);

    out->config_mode = wifi_portal_is_config_mode();
    strlcpy(out->ap_ssid, wifi_portal_get_ap_ssid(), sizeof(out->ap_ssid));
    strlcpy(out->ip, wifi_portal_get_ip(), sizeof(out->ip));
    if (!out->config_mode) {
        strlcpy(out->wifi_ssid, wifi_portal_get_ssid(), sizeof(out->wifi_ssid));
        out->rssi = wifi_portal_get_rssi();
    }
    out->free_heap = (uint32_t)esp_get_free_heap_size();
    out->min_free_heap = (uint32_t)esp_get_minimum_free_heap_size();
}

/* ------------------------------------------------------------------------- */
/* Cloud bootstrap (OTA config / activation)                                 */
/* ------------------------------------------------------------------------- */

static void fill_ota_device(ota_device_info_t *dev)
{
    memset(dev, 0, sizeof(*dev));
    strlcpy(dev->mac, s_mac_str, sizeof(dev->mac));
    strlcpy(dev->uuid, s_uuid, sizeof(dev->uuid));
    dev->user_agent = s_user_agent;
    dev->flash_size = s_flash_size;
    dev->wifi_ssid = wifi_portal_get_ssid();
    dev->wifi_rssi = wifi_portal_get_rssi();
    dev->wifi_ip = wifi_portal_get_ip();
}

/* Returns 0 = ready with ws config, 1 = activation cycle finished (re-query), 2 = failure (retry). */
static int ota_bootstrap_once(char *err, size_t err_size)
{
    ota_device_info_t dev;
    fill_ota_device(&dev);

    ota_ws_info_t ws;
    memset(&ws, 0, sizeof(ws));
    char code[16] = {0};
    char msg[160] = {0};
    ota_fetch_result_t result = ota_client_fetch(&dev, CONFIG_JARVIS_OTA_URL, &ws,
                                                 code, sizeof(code), msg, sizeof(msg), err, err_size);
    if (result == OTA_FETCH_READY) {
        strlcpy(s_ws_url, ws.url, sizeof(s_ws_url));
        strlcpy(s_ws_token, ws.token, sizeof(s_ws_token));
        s_ws_protocol_version = ws.protocol_version;
        set_activation_fields(NULL, NULL);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_st.ws_url, s_ws_url, sizeof(s_st.ws_url));
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Cloud config ready: websocket=%s protocol=%d token=%s",
                 s_ws_url, s_ws_protocol_version, s_ws_token[0] != '\0' ? "yes" : "no");
        return 0;
    }

    if (result == OTA_FETCH_ACTIVATION) {
        set_activation_fields(code, msg);
        assistant_set_state(ASSISTANT_STATE_ACTIVATION, NULL);
        ESP_LOGW(TAG, "==================== XIAOZHI ACTIVATION ====================");
        ESP_LOGW(TAG, "  Activation code : %s", code);
        ESP_LOGW(TAG, "  Message         : %s", msg);
        ESP_LOGW(TAG, "  Open https://xiaozhi.me/ and bind this device with the code above.");
        ESP_LOGW(TAG, "============================================================");
        if (ota_client_wait_activation(&dev, CONFIG_JARVIS_OTA_URL)) {
            ESP_LOGI(TAG, "Device activated successfully");
            set_activation_fields(NULL, NULL);
        }
        return 1;
    }

    return 2;
}

static void bootstrap_forever(void)
{
    uint32_t backoff_ms = 5000;
    for (;;) {
        assistant_set_state(ASSISTANT_STATE_PROVISIONING, NULL);
        char err[128] = {0};
        int result = ota_bootstrap_once(err, sizeof(err));
        if (result == 0) {
            assistant_set_state(ASSISTANT_STATE_READY, NULL);
            return;
        }
        if (result == 1) {
            /* Activation round finished (bound or timed out): re-query immediately. */
            vTaskDelay(pdMS_TO_TICKS(800));
            backoff_ms = 5000;
            continue;
        }
        ESP_LOGE(TAG, "Cloud bootstrap failed: %s (retrying in %u s)", err, (unsigned)(backoff_ms / 1000));
        assistant_set_state(ASSISTANT_STATE_ERROR, err);
        vTaskDelay(pdMS_TO_TICKS(backoff_ms));
        backoff_ms = backoff_ms < 30000 ? backoff_ms * 2 : 30000;
    }
}

/* ------------------------------------------------------------------------- */
/* WebSocket protocol                                                        */
/* ------------------------------------------------------------------------- */

static bool ws_send_text(const char *text)
{
    if (s_ws == NULL || !esp_websocket_client_is_connected(s_ws)) {
        return false;
    }
    int sent = esp_websocket_client_send_text(s_ws, text, (int)strlen(text), pdMS_TO_TICKS(WS_TEXT_TIMEOUT_MS));
    if (sent < 0) {
        ESP_LOGW(TAG, "WebSocket text send failed");
        return false;
    }
    return true;
}

static bool ws_send_listen(const char *state, const char *mode)
{
    char json[256];
    if (mode != NULL) {
        snprintf(json, sizeof(json),
                 "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"%s\",\"mode\":\"%s\"}",
                 s_session_id, state, mode);
    } else {
        snprintf(json, sizeof(json),
                 "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"%s\"}", s_session_id, state);
    }
    ESP_LOGI(TAG, ">> %s", json);
    return ws_send_text(json);
}

static bool ws_send_abort(void)
{
    char json[192];
    snprintf(json, sizeof(json), "{\"session_id\":\"%s\",\"type\":\"abort\"}", s_session_id);
    return ws_send_text(json);
}

static bool ws_send_listen_detect(const char *text)
{
    char json[256];
    snprintf(json, sizeof(json),
             "{\"session_id\":\"%s\",\"type\":\"listen\",\"state\":\"detect\",\"text\":\"%s\"}",
             s_session_id, text);
    ESP_LOGI(TAG, ">> %s", json);
    return ws_send_text(json);
}

/* Sends one JSON-RPC payload wrapped in the xiaozhi "mcp" envelope. */
static bool ws_send_mcp_json(const char *payload)
{
    if (s_ws == NULL || !esp_websocket_client_is_connected(s_ws) || payload == NULL) {
        return false;
    }
    size_t cap = strlen(payload) + sizeof(s_session_id) + 96;
    char *msg = malloc(cap);
    if (msg == NULL) {
        return false;
    }
    snprintf(msg, cap, "{\"session_id\":\"%s\",\"type\":\"mcp\",\"payload\":%s}",
             s_session_id, payload);
    bool ok = ws_send_text(msg);
    free(msg);
    return ok;
}

/* Posts a lightweight event (button / wake word) to the supervisor task. */
static void post_event(uint8_t type)
{
    if (s_evt_q == NULL) {
        return;
    }
    assistant_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    if (xQueueSend(s_evt_q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full; dropped event %u", (unsigned)type);
    }
}

/* Matches STT text against local music/volume commands. Returns true when the
 * turn should be handled locally (cloud LLM reply is aborted). */
static bool queue_local_command(const char *text)
{
    if (text == NULL || s_evt_q == NULL) {
        return false;
    }
    assistant_event_t ev;
    memset(&ev, 0, sizeof(ev));
    if (!local_cmd_parse(text, &ev.cmd)) {
        return false;
    }
    ev.type = EVENT_LOCAL_CMD;
    if (xQueueSend(s_evt_q, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Event queue full; local command dropped");
        return false;
    }
    ESP_LOGI(TAG, "STT \"%s\" matched local command %s", text, local_cmd_name(ev.cmd.kind));
    return true;
}

/* Called from the capture task for every 60 ms Opus frame. */
static void ws_send_audio_frame(const uint8_t *opus, size_t len)
{
    if (s_ws == NULL || !s_ws_connected || len == 0 || len > WS_RX_OPUS_MAX) {
        return;
    }
    int sent = -1;
    if (s_ws_protocol_version == 2) {
        uint8_t frame[sizeof(binary_protocol2_t) + WS_RX_OPUS_MAX];
        if (len + sizeof(binary_protocol2_t) > sizeof(frame)) {
            return;
        }
        binary_protocol2_t *hdr = (binary_protocol2_t *)frame;
        hdr->version = htons(2);
        hdr->type = 0;
        hdr->reserved = 0;
        hdr->timestamp = htonl((uint32_t)(esp_timer_get_time() / 1000) - s_audio_start_ms);
        hdr->payload_size = htonl((uint32_t)len);
        memcpy(frame + sizeof(binary_protocol2_t), opus, len);
        sent = esp_websocket_client_send_bin(s_ws, (const char *)frame,
                                             (int)(sizeof(binary_protocol2_t) + len), pdMS_TO_TICKS(WS_BINARY_TIMEOUT_MS));
    } else if (s_ws_protocol_version == 3) {
        uint8_t frame[sizeof(binary_protocol3_t) + WS_RX_OPUS_MAX];
        if (len + sizeof(binary_protocol3_t) > sizeof(frame)) {
            return;
        }
        binary_protocol3_t *hdr = (binary_protocol3_t *)frame;
        hdr->type = 0;
        hdr->reserved = 0;
        hdr->payload_size = htons((uint16_t)len);
        memcpy(frame + sizeof(binary_protocol3_t), opus, len);
        sent = esp_websocket_client_send_bin(s_ws, (const char *)frame,
                                             (int)(sizeof(binary_protocol3_t) + len), pdMS_TO_TICKS(WS_BINARY_TIMEOUT_MS));
    } else {
        sent = esp_websocket_client_send_bin(s_ws, (const char *)opus, (int)len, pdMS_TO_TICKS(WS_BINARY_TIMEOUT_MS));
    }
    if (sent < 0) {
        ESP_LOGW(TAG, "Failed to send audio frame (%u bytes)", (unsigned)len);
    }
}

/* Must NOT hold s_lock (takes it internally). */
static void handle_ws_tts_start(void)
{
    /* In auto ("continuous") listening the microphone is still streaming when
     * the reply starts; stop it first so the speaker is not captured. */
    audio_stop_listening();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tts_accepting = true;
    s_tts_finished = false;
    s_reply_buffer[0] = '\0';
    s_st.last_assistant_text[0] = '\0';
    xSemaphoreGive(s_lock);

    audio_playback_begin();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply_state_locked(ASSISTANT_STATE_SPEAKING, NULL);
    xSemaphoreGive(s_lock);
}

static void handle_ws_tts_stop(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tts_accepting = false;
    s_tts_finished = true;
    xSemaphoreGive(s_lock);
    audio_playback_finish();
}

static void handle_ws_reply_text(const char *text)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t used = strlen(s_reply_buffer);
    if (used < sizeof(s_reply_buffer) - 1) {
        strlcpy(s_reply_buffer + used, text, sizeof(s_reply_buffer) - used);
    }
    strlcpy(s_st.last_assistant_text, s_reply_buffer, sizeof(s_st.last_assistant_text));
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "<< %s", text);
}

static void handle_ws_binary(const uint8_t *payload, size_t len)
{
    if (payload == NULL || len == 0) {
        return;
    }
    bool accept;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    accept = s_tts_accepting;
    xSemaphoreGive(s_lock);
    if (accept) {
        audio_playback_push(payload, len);
    }
}

static void handle_ws_json(const char *data, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(data, len);
    if (root == NULL) {
        ESP_LOGW(TAG, "Invalid JSON from server (%u bytes)", (unsigned)len);
        return;
    }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    if (!cJSON_IsString(type)) {
        cJSON_Delete(root);
        return;
    }

    if (strcmp(type->valuestring, "hello") == 0) {
        cJSON *transport = cJSON_GetObjectItem(root, "transport");
        if (!cJSON_IsString(transport) || strcmp(transport->valuestring, "websocket") != 0) {
            ESP_LOGW(TAG, "Unsupported server hello transport");
            cJSON_Delete(root);
            return;
        }
        cJSON *session = cJSON_GetObjectItem(root, "session_id");
        int sample_rate = 24000;
        int frame_duration = 60;
        cJSON *audio_params = cJSON_GetObjectItem(root, "audio_params");
        if (cJSON_IsObject(audio_params)) {
            cJSON *sr = cJSON_GetObjectItem(audio_params, "sample_rate");
            cJSON *fd = cJSON_GetObjectItem(audio_params, "frame_duration");
            if (cJSON_IsNumber(sr)) sample_rate = sr->valueint;
            if (cJSON_IsNumber(fd)) frame_duration = fd->valueint;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_session_id, cJSON_IsString(session) ? session->valuestring : "", sizeof(s_session_id));
        s_ws_connected = true;
        s_st.ws_connected = true;
        xSemaphoreGive(s_lock);
        ESP_LOGI(TAG, "Server hello: session=%s, TTS %d Hz / %d ms", s_session_id, sample_rate, frame_duration);
        xEventGroupSetBits(s_ws_events, WS_EVT_HELLO);
    } else if (strcmp(type->valuestring, "tts") == 0) {
        cJSON *state = cJSON_GetObjectItem(root, "state");
        if (cJSON_IsString(state)) {
            if (strcmp(state->valuestring, "start") == 0) {
                handle_ws_tts_start();
            } else if (strcmp(state->valuestring, "stop") == 0) {
                handle_ws_tts_stop();
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                cJSON *text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    handle_ws_reply_text(text->valuestring);
                }
            }
        }
    } else if (strcmp(type->valuestring, "stt") == 0) {
        cJSON *text = cJSON_GetObjectItem(root, "text");
        if (cJSON_IsString(text)) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            strlcpy(s_st.last_user_text, text->valuestring, sizeof(s_st.last_user_text));
            xSemaphoreGive(s_lock);
            ESP_LOGI(TAG, ">> %s", text->valuestring);
            queue_local_command(text->valuestring);
        }
    } else if (strcmp(type->valuestring, "mcp") == 0) {
        cJSON *payload = cJSON_GetObjectItem(root, "payload");
        if (cJSON_IsObject(payload)) {
            char *resp = mcp_server_handle(payload);
            if (resp != NULL) {
                ws_send_mcp_json(resp);
                cJSON_free(resp);
            }
        }
    } else if (strcmp(type->valuestring, "llm") == 0) {
        cJSON *emotion = cJSON_GetObjectItem(root, "emotion");
        if (cJSON_IsString(emotion)) {
            ESP_LOGD(TAG, "Emotion: %s", emotion->valuestring);
        }
    } else if (strcmp(type->valuestring, "system") == 0) {
        cJSON *command = cJSON_GetObjectItem(root, "command");
        if (cJSON_IsString(command)) {
            ESP_LOGI(TAG, "Server command: %s", command->valuestring);
        }
    } else if (strcmp(type->valuestring, "error") == 0) {
        cJSON *message = cJSON_GetObjectItem(root, "message");
        if (cJSON_IsString(message)) {
            set_status_error("云端错误：%s", message->valuestring);
        }
    } else {
        ESP_LOGD(TAG, "Unhandled server message type: %s", type->valuestring);
    }

    cJSON_Delete(root);
}

static void set_ws_connected(bool connected)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ws_connected = connected;
    s_st.ws_connected = connected;
    xSemaphoreGive(s_lock);
}

static void ws_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "WebSocket connected");
        xEventGroupSetBits(s_ws_events, WS_EVT_CONNECTED);
        break;

    case WEBSOCKET_EVENT_DATA: {
        if (data == NULL || data->data_ptr == NULL || data->data_len <= 0) {
            break;
        }
        if (data->op_code == 0x01 || data->op_code == 0x00) {
            if (data->payload_offset == 0) {
                s_ws_text_len = 0;
            }
            if (s_ws_text_len + data->data_len < WS_TEXT_MAX) {
                memcpy(s_ws_text + s_ws_text_len, data->data_ptr, (size_t)data->data_len);
                s_ws_text_len += data->data_len;
            }
            if (data->payload_offset + data->data_len >= data->payload_len) {
                s_ws_text[s_ws_text_len] = '\0';
                handle_ws_json(s_ws_text, (size_t)s_ws_text_len);
                s_ws_text_len = 0;
            }
        } else if (data->op_code == 0x02) {
            const uint8_t *payload = (const uint8_t *)data->data_ptr;
            size_t len = (size_t)data->data_len;
            if (s_ws_protocol_version == 2) {
                if (len < sizeof(binary_protocol2_t)) {
                    break;
                }
                const binary_protocol2_t *hdr = (const binary_protocol2_t *)payload;
                size_t payload_size = ntohl(hdr->payload_size);
                if (payload_size > len - sizeof(binary_protocol2_t)) {
                    break;
                }
                payload += sizeof(binary_protocol2_t);
                len = payload_size;
            } else if (s_ws_protocol_version == 3) {
                if (len < sizeof(binary_protocol3_t)) {
                    break;
                }
                const binary_protocol3_t *hdr = (const binary_protocol3_t *)payload;
                size_t payload_size = ntohs(hdr->payload_size);
                if (payload_size > len - sizeof(binary_protocol3_t)) {
                    break;
                }
                payload += sizeof(binary_protocol3_t);
                len = payload_size;
            }
            handle_ws_binary(payload, len);
        }
        break;
    }

    case WEBSOCKET_EVENT_ERROR: {
        int err_code = data != NULL ? data->error_handle.esp_tls_last_esp_err : 0;
        ESP_LOGW(TAG, "WebSocket error (tls=%d, http=%d)", err_code,
                 data != NULL ? data->error_handle.esp_ws_handshake_status_code : 0);
        set_ws_connected(false);
        xEventGroupSetBits(s_ws_events, WS_EVT_ERROR | WS_EVT_CLOSED);
        break;
    }

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGW(TAG, "WebSocket closed");
        set_ws_connected(false);
        xEventGroupSetBits(s_ws_events, WS_EVT_CLOSED);
        break;

    default:
        break;
    }
}

static void ws_close_client(void)
{
    if (s_ws != NULL) {
        esp_websocket_client_close(s_ws, pdMS_TO_TICKS(WS_CLOSE_TIMEOUT_MS));
        esp_websocket_client_stop(s_ws);
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ws_connected = false;
    s_st.ws_connected = false;
    s_session_id[0] = '\0';
    clear_tts_flags_locked();
    xSemaphoreGive(s_lock);
}

/* Records err, closes the client and reports failure. */
static bool ws_fail(char *err, size_t err_size, const char *message)
{
    snprintf(err, err_size, "%s", message);
    ws_close_client();
    return false;
}

/* Returns true once the WebSocket is connected and the server hello was parsed. */
static bool ws_connect_and_handshake(char *err, size_t err_size)
{
    if (s_ws != NULL && s_ws_connected && esp_websocket_client_is_connected(s_ws)) {
        return true;
    }
    if (s_ws != NULL) {
        ws_close_client();
    }
    if (s_ws_url[0] == '\0') {
        snprintf(err, err_size, "云端地址为空，请稍后重试");
        return false;
    }

    char auth[240];
    if (s_ws_token[0] == '\0') {
        auth[0] = '\0';
    } else if (strchr(s_ws_token, ' ') != NULL) {
        snprintf(auth, sizeof(auth), "Authorization: %s\r\n", s_ws_token);
    } else {
        snprintf(auth, sizeof(auth), "Authorization: Bearer %s\r\n", s_ws_token);
    }
    snprintf(s_ws_headers, sizeof(s_ws_headers),
             "%sProtocol-Version: %d\r\nDevice-Id: %s\r\nClient-Id: %s\r\n",
             auth, s_ws_protocol_version, s_mac_str, s_uuid);

    xEventGroupClearBits(s_ws_events, WS_EVT_CONNECTED | WS_EVT_HELLO | WS_EVT_CLOSED | WS_EVT_ERROR);

    esp_websocket_client_config_t cfg = {
        .uri = s_ws_url,
        .headers = s_ws_headers,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = WS_CLIENT_BUFFER_SIZE,
        .task_stack = WS_CLIENT_TASK_STACK,
        .task_prio = WS_CLIENT_TASK_PRIO,
        .network_timeout_ms = WS_NETWORK_TIMEOUT_MS,
        .reconnect_timeout_ms = WS_RECONNECT_TIMEOUT_MS,
        .disable_auto_reconnect = true,
        .enable_close_reconnect = false,
        .ping_interval_sec = WS_PING_INTERVAL_SEC,
        .pingpong_timeout_sec = WS_PINGPONG_TIMEOUT_SEC,
        .user_agent = s_user_agent,
    };

    s_ws = esp_websocket_client_init(&cfg);
    if (s_ws == NULL) {
        snprintf(err, err_size, "创建语音连接失败");
        return false;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (esp_websocket_client_start(s_ws) != ESP_OK) {
        return ws_fail(err, err_size, "启动语音连接失败");
    }

    EventBits_t bits = xEventGroupWaitBits(s_ws_events, WS_EVT_CONNECTED | WS_EVT_ERROR | WS_EVT_CLOSED,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(WS_CONNECT_TIMEOUT_MS));
    if (!(bits & WS_EVT_CONNECTED)) {
        return ws_fail(err, err_size, "无法连接小智语音服务，请检查网络");
    }

    char hello[320];
    snprintf(hello, sizeof(hello),
             "{\"type\":\"hello\",\"version\":%d,\"features\":{\"mcp\":true,\"aec\":false,\"glyph_push\":false},"
             "\"transport\":\"websocket\",\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,"
             "\"channels\":1,\"frame_duration\":60}}",
             s_ws_protocol_version);
    ESP_LOGI(TAG, ">> %s", hello);
    if (!ws_send_text(hello)) {
        return ws_fail(err, err_size, "发送握手消息失败");
    }

    bits = xEventGroupWaitBits(s_ws_events, WS_EVT_HELLO | WS_EVT_ERROR | WS_EVT_CLOSED,
                               pdFALSE, pdFALSE, pdMS_TO_TICKS(WS_CONNECT_TIMEOUT_MS));
    if (!(bits & WS_EVT_HELLO)) {
        return ws_fail(err, err_size, "等待云端握手超时，请稍后重试");
    }
    return true;
}

/* ------------------------------------------------------------------------- */
/* Conversation control (runs on the supervisor task)                        */
/* ------------------------------------------------------------------------- */

static void disarm_wake_word(void)
{
    s_wake_armed = false;
    audio_wake_word_stop();
}

static void wake_word_event_cb(void)
{
    post_event(EVENT_WAKE_WORD);
}

static bool start_capture_listening(bool auto_mode)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    clear_tts_flags_locked();
    s_audio_start_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_listen_auto = auto_mode;
    s_listen_since_us = esp_timer_get_time();
    s_last_voice_us = s_listen_since_us;
    s_listen_heard_speech = false;
    xSemaphoreGive(s_lock);

    if (audio_start_listening(ws_send_audio_frame) != ESP_OK) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply_state_locked(ASSISTANT_STATE_LISTENING, NULL);
    xSemaphoreGive(s_lock);
    return true;
}

static bool begin_listening(bool auto_mode)
{
    if (!ws_send_listen("start", auto_mode ? "auto" : "manual")) {
        return false;
    }
    return start_capture_listening(auto_mode);
}

/* Plays the short spoken acknowledgement ("我在") stored in prompt_sound.h. */
static void play_wake_prompt(void)
{
    audio_playback_begin();
    size_t offset = 0;
    for (size_t i = 0; i < WAKE_PROMPT_FRAME_COUNT; ++i) {
        uint16_t len = k_wake_prompt_lens[i];
        audio_playback_push(k_wake_prompt_data + offset, len);
        offset += len;
    }
    audio_playback_finish();
}

static void wait_prompt_and_release_output(void)
{
    const int64_t deadline = esp_timer_get_time() + PROMPT_DRAIN_TIMEOUT_US;
    while (!audio_playback_drained() && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(PROMPT_DRAIN_POLL_MS));
    }
    audio_playback_abort();
}

static void start_turn(bool from_wake)
{
    music_player_pause_for_voice();
    disarm_wake_word();
    assistant_set_state(ASSISTANT_STATE_CONNECTING, NULL);
    audio_playback_abort();

    if (from_wake) {
        ESP_LOGI(TAG, "Wake word \"%s\" triggered a new turn", WAKE_WORD_TEXT);
        play_wake_prompt();
    }

    char err[128] = {0};
    if (!ws_connect_and_handshake(err, sizeof(err))) {
        if (from_wake) {
            wait_prompt_and_release_output();
        }
        assistant_set_state(ASSISTANT_STATE_ERROR, err);
        return;
    }

    if (from_wake) {
        ws_send_listen_detect(WAKE_WORD_TEXT);
        wait_prompt_and_release_output();
    }

    /* Wake word turns and follow-ups use server-side VAD ("auto"); a BOOT press
     * keeps the classic push-to-talk behaviour ("manual"). */
    if (!begin_listening(from_wake)) {
        ws_close_client();
        assistant_set_state(ASSISTANT_STATE_ERROR, "无法开始录音，请重试");
    }
}

static void finish_listening(void)
{
    audio_stop_listening();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    apply_state_locked(ASSISTANT_STATE_THINKING, NULL);
    s_thinking_since_us = esp_timer_get_time();
    xSemaphoreGive(s_lock);

    if (!ws_send_listen("stop", NULL)) {
        ws_close_client();
        assistant_set_state(ASSISTANT_STATE_ERROR, "语音连接已断开，请重试");
    }
}

static void barge_in(void)
{
    ws_send_abort();
    audio_playback_abort();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    clear_tts_flags_locked();
    xSemaphoreGive(s_lock);

    if (!begin_listening(false)) {
        ws_close_client();
        assistant_set_state(ASSISTANT_STATE_ERROR, "无法开始录音，请重试");
    }
}

/* Ends the cloud session and falls back to wake word standby. */
static void end_conversation(void)
{
    audio_stop_listening();
    audio_playback_abort();
    ws_send_listen("stop", NULL);
    ws_close_client();
    audio_playback_abort(); /* in case a late tts start raced with the close */

    xSemaphoreTake(s_lock, portMAX_DELAY);
    clear_tts_flags_locked();
    s_listen_auto = false;
    apply_state_locked(ASSISTANT_STATE_READY, NULL);
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Conversation idle: waiting for wake word \"%s\"", WAKE_WORD_TEXT);
}

/* Called once the reply has been played completely: immediately re-open the
 * microphone for a follow-up instead of going idle. */
static void complete_speaking_turn(void)
{
    audio_playback_abort();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    clear_tts_flags_locked();
    xSemaphoreGive(s_lock);

    /* Small gap so the I2S DMA tail and the room echo die down. */
    vTaskDelay(pdMS_TO_TICKS(FOLLOWUP_DRAIN_DELAY_MS));

    if (s_ws != NULL && s_ws_connected && ws_send_listen("start", "auto") &&
        start_capture_listening(true)) {
        ESP_LOGI(TAG, "Continuous conversation: listening for follow-up (timeout %d s)",
                 CONFIG_JARVIS_FOLLOWUP_TIMEOUT_SEC);
        return;
    }

    /* Session gone or capture failed: drop it and wait for the wake word. */
    ws_close_client();
    assistant_set_state(ASSISTANT_STATE_READY, NULL);
}

/* ------------------------------------------------------------------------- */
/* BOOT button                                                               */
/* ------------------------------------------------------------------------- */

static void button_task(void *arg)
{
    (void)arg;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOOT_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    bool last_raw = false;
    int debounce = 0;
    bool pressed = false;
    bool long_fired = false;
    int64_t press_start = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(BOOT_POLL_MS));
        bool raw = gpio_get_level(BOOT_BUTTON_GPIO) == 0;
        if (raw != last_raw) {
            last_raw = raw;
            debounce = 0;
            continue;
        }
        if (++debounce < BOOT_DEBOUNCE_SAMPLES) {
            continue;
        }

        if (raw != pressed) {
            pressed = raw;
            if (pressed) {
                press_start = esp_timer_get_time();
                long_fired = false;
            } else {
                int64_t held = esp_timer_get_time() - press_start;
                if (!long_fired && held >= BOOT_SHORT_PRESS_MIN_US) {
                    post_event(EVENT_BUTTON);
                }
            }
        }

        if (pressed && !long_fired && (esp_timer_get_time() - press_start) >= BOOT_LONG_PRESS_RESET_US) {
            long_fired = true;
            ESP_LOGW(TAG, "BOOT long press: entering Wi-Fi configuration mode");
            wifi_portal_forget_and_restart();
            vTaskDelay(pdMS_TO_TICKS(BOOT_RESET_SETTLE_MS));
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Supervisor task                                                           */
/* ------------------------------------------------------------------------- */

static void assistant_task(void *arg)
{
    (void)arg;

    bootstrap_forever();
    xQueueReset(s_evt_q); /* drop any presses made while bootstrapping */

    for (;;) {
        assistant_event_t ev;
        memset(&ev, 0, sizeof(ev));
        bool got_event = xQueueReceive(s_evt_q, &ev, pdMS_TO_TICKS(30)) == pdTRUE;

        assistant_state_t state;
        bool ws_connected_flag;
        bool tts_finished;
        int64_t thinking_since;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        state = s_st.state;
        ws_connected_flag = s_ws_connected;
        tts_finished = s_tts_finished;
        thinking_since = s_thinking_since_us;
        xSemaphoreGive(s_lock);

        /* Server closed the WebSocket while we were idle or in a conversation. */
        if (s_ws != NULL && !ws_connected_flag && state != ASSISTANT_STATE_CONNECTING) {
            bool was_active = state == ASSISTANT_STATE_LISTENING || state == ASSISTANT_STATE_THINKING ||
                              state == ASSISTANT_STATE_SPEAKING;
            audio_stop_listening();
            audio_playback_abort();
            ws_close_client();
            if (was_active) {
                assistant_set_state(ASSISTANT_STATE_ERROR, "语音连接已断开，请再按一次 BOOT 键重试");
            } else {
                assistant_set_state(ASSISTANT_STATE_READY, NULL);
            }
            state = was_active ? ASSISTANT_STATE_ERROR : ASSISTANT_STATE_READY;
            got_event = false;
        }

        /* TTS finished and all queued audio has been played: continue the
         * conversation immediately instead of going idle. */
        if (state == ASSISTANT_STATE_SPEAKING && tts_finished && audio_playback_drained()) {
            complete_speaking_turn();
            continue;
        }

        /* Follow-up listening window: track voice activity, expire on silence. */
        if (state == ASSISTANT_STATE_LISTENING && s_listen_auto) {
            int64_t now = esp_timer_get_time();
            if (audio_vad_speech_active()) {
                s_last_voice_us = now;
                s_listen_heard_speech = true;
            }
            const int64_t reference = s_listen_heard_speech ? s_last_voice_us : s_listen_since_us;
            const int64_t limit = s_listen_heard_speech ? FOLLOWUP_REPLY_TIMEOUT_US : FOLLOWUP_TIMEOUT_US;
            if (now - reference > limit) {
                ESP_LOGI(TAG, "Follow-up window expired (%s)",
                         s_listen_heard_speech ? "no reply from cloud" : "no speech");
                end_conversation();
                continue;
            }
        }

        /* Safety net: do not stay in THINKING forever if the cloud goes silent. */
        if (state == ASSISTANT_STATE_THINKING && (esp_timer_get_time() - thinking_since) > THINKING_TIMEOUT_US) {
            ws_send_abort();
            ws_close_client();
            assistant_set_state(ASSISTANT_STATE_ERROR, "云端响应超时，请再按一次 BOOT 键重试");
            state = ASSISTANT_STATE_ERROR;
            got_event = false;
        }

        /* Arm the wake word only while idle; other states own the microphone. */
        if (state == ASSISTANT_STATE_READY && !s_wake_armed) {
            if (audio_wake_word_available() && audio_wake_word_start(wake_word_event_cb) == ESP_OK) {
                s_wake_armed = true;
            }
        }

        /* Back in standby: resume music that was paused by a voice turn. */
        if (state == ASSISTANT_STATE_READY && (s_wake_armed || !audio_wake_word_available()) &&
            music_player_paused_by_voice()) {
            music_player_resume_after_voice();
            ESP_LOGI(TAG, "Resuming U disk music after voice turn");
        }

        if (!got_event) {
            continue;
        }

        if (ev.type == EVENT_LOCAL_CMD) {
            ws_send_abort();
            end_conversation();
            bool ok = local_cmd_execute(&ev.cmd);
            if (ev.cmd.kind == LOCAL_CMD_MUSIC_PLAY_SONG) {
                ESP_LOGI(TAG, "Local command %s (\"%s\") -> %s", local_cmd_name(ev.cmd.kind), ev.cmd.name,
                         ok ? "ok" : "failed");
            } else {
                ESP_LOGI(TAG, "Local command %s -> %s", local_cmd_name(ev.cmd.kind), ok ? "ok" : "failed");
            }
            continue;
        }

        if (ev.type == EVENT_WAKE_WORD) {
            if (state == ASSISTANT_STATE_READY) {
                start_turn(true);
            }
            continue;
        }

        switch (state) {
        case ASSISTANT_STATE_READY:
        case ASSISTANT_STATE_ERROR:
            start_turn(false);
            break;
        case ASSISTANT_STATE_LISTENING:
            if (s_listen_auto && !s_listen_heard_speech) {
                /* BOOT press during a silent follow-up window dismisses it. */
                end_conversation();
            } else {
                finish_listening();
            }
            break;
        case ASSISTANT_STATE_SPEAKING:
            barge_in();
            break;
        case ASSISTANT_STATE_THINKING:
        case ASSISTANT_STATE_CONNECTING:
        default:
            break;
        }
    }
}

void assistant_start(void)
{
    if (s_lock == NULL) {
        assistant_init();
    }
    s_evt_q = xQueueCreate(8, sizeof(assistant_event_t));
    if (xTaskCreate(button_task, "boot_button", 3072, NULL, 6, NULL) != pdPASS ||
        xTaskCreate(assistant_task, "assistant", 16384, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create assistant tasks");
    }
}
