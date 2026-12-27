#include "assistant.h"
#include "audio.h"
#include "board_config.h"
#include "mcp_server.h"
#include "music_player.h"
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
#include "esp_chip_info.h"
#include "esp_crt_bundle.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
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

#define OTA_RESPONSE_MAX        4096
#define WS_TEXT_MAX             8192
#define WS_RX_OPUS_MAX          2048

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

/* Local voice commands matched from the cloud STT transcript (music / volume).
 * Produced on the WebSocket task, consumed by the supervisor task. */
typedef enum {
    LC_NONE = 0,
    LC_MUSIC_PLAY,
    LC_MUSIC_PLAY_SONG,
    LC_MUSIC_PAUSE,
    LC_MUSIC_RESUME,
    LC_MUSIC_STOP,
    LC_MUSIC_NEXT,
    LC_MUSIC_PREV,
    LC_VOL_UP,
    LC_VOL_DOWN,
    LC_VOL_SET,
} local_cmd_kind_t;

typedef struct {
    local_cmd_kind_t kind;
    int value;
    char name[MUSIC_TRACK_NAME_MAX];
} local_cmd_t;

static local_cmd_t s_local_cmd;

/* Machine-readable state name; the web UI maps it to localized titles. */
static const char *state_to_text(assistant_state_t state)
{
    switch (state) {
    case ASSISTANT_STATE_BOOT: return "BOOT";
    case ASSISTANT_STATE_WIFI_CONFIG: return "WIFI_CONFIG";
    case ASSISTANT_STATE_PROVISIONING: return "PROVISIONING";
    case ASSISTANT_STATE_ACTIVATION: return "ACTIVATION";
    case ASSISTANT_STATE_READY: return "READY";
    case ASSISTANT_STATE_CONNECTING: return "CONNECTING";
    case ASSISTANT_STATE_LISTENING: return "LISTENING";
    case ASSISTANT_STATE_THINKING: return "THINKING";
    case ASSISTANT_STATE_SPEAKING: return "SPEAKING";
    case ASSISTANT_STATE_ERROR: return "ERROR";
    default: return "READY";
    }
}

static led_mode_t state_to_led(assistant_state_t state)
{
    switch (state) {
    case ASSISTANT_STATE_WIFI_CONFIG: return LED_MODE_WIFI_CONFIG;
    case ASSISTANT_STATE_PROVISIONING: return LED_MODE_PROVISIONING;
    case ASSISTANT_STATE_ACTIVATION: return LED_MODE_ACTIVATION;
    case ASSISTANT_STATE_READY: return LED_MODE_READY;
    case ASSISTANT_STATE_CONNECTING: return LED_MODE_CONNECTING;
    case ASSISTANT_STATE_LISTENING: return LED_MODE_LISTENING;
    case ASSISTANT_STATE_THINKING: return LED_MODE_THINKING;
    case ASSISTANT_STATE_SPEAKING: return LED_MODE_SPEAKING;
    case ASSISTANT_STATE_ERROR: return LED_MODE_ERROR;
    case ASSISTANT_STATE_BOOT:
    default: return LED_MODE_CONNECTING;
    }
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
/* HTTPS helpers (OTA bootstrap + activation)                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} http_resp_ctx_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != NULL && evt->data_len > 0) {
        http_resp_ctx_t *ctx = (http_resp_ctx_t *)evt->user_data;
        if (ctx->len + (size_t)evt->data_len < ctx->cap) {
            memcpy(ctx->buf + ctx->len, evt->data, (size_t)evt->data_len);
            ctx->len += (size_t)evt->data_len;
            ctx->buf[ctx->len] = '\0';
        }
    }
    return ESP_OK;
}

/* Returns HTTP status code, or -1 on transport error. */
static int https_post_json(const char *url, const char *body, char *resp, size_t resp_size)
{
    http_resp_ctx_t ctx = {.buf = resp, .cap = resp_size, .len = 0};
    if (resp_size > 0) {
        resp[0] = '\0';
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 12000,
        .event_handler = http_event_handler,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (client == NULL) {
        return -1;
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Device-Id", s_mac_str);
    esp_http_client_set_header(client, "Client-Id", s_uuid);
    esp_http_client_set_header(client, "Activation-Version", "1");
    esp_http_client_set_header(client, "Accept-Language", "zh-CN");
    esp_http_client_set_header(client, "User-Agent", s_user_agent);

    esp_http_client_set_post_field(client, body, (int)strlen(body));
    esp_err_t err = esp_http_client_perform(client);
    int status = -1;
    if (err == ESP_OK) {
        status = esp_http_client_get_status_code(client);
    } else {
        ESP_LOGW(TAG, "HTTP POST %s failed: %s", url, esp_err_to_name(err));
    }
    esp_http_client_cleanup(client);
    return status;
}

static char *build_ota_body(void)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON_AddStringToObject(root, "language", "zh-CN");
    cJSON_AddNumberToObject(root, "flash_size", (double)s_flash_size);
    char heap_str[24];
    snprintf(heap_str, sizeof(heap_str), "%u", (unsigned)esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "minimum_free_heap_size", heap_str);
    cJSON_AddStringToObject(root, "mac_address", s_mac_str);
    cJSON_AddStringToObject(root, "uuid", s_uuid);
    cJSON_AddStringToObject(root, "chip_model_name", CONFIG_IDF_TARGET);

    esp_chip_info_t chip;
    esp_chip_info(&chip);
    cJSON *chip_info = cJSON_AddObjectToObject(root, "chip_info");
    cJSON_AddNumberToObject(chip_info, "model", chip.model);
    cJSON_AddNumberToObject(chip_info, "cores", chip.cores);
    cJSON_AddNumberToObject(chip_info, "revision", chip.revision);
    cJSON_AddNumberToObject(chip_info, "features", chip.features);

    const esp_app_desc_t *desc = esp_app_get_description();
    cJSON *app = cJSON_AddObjectToObject(root, "application");
    cJSON_AddStringToObject(app, "name", desc->project_name);
    cJSON_AddStringToObject(app, "version", desc->version);
    char compile_time[64];
    snprintf(compile_time, sizeof(compile_time), "%sT%sZ", desc->date, desc->time);
    cJSON_AddStringToObject(app, "compile_time", compile_time);
    cJSON_AddStringToObject(app, "idf_version", desc->idf_ver);
    char sha[65];
    for (int i = 0; i < 32; ++i) {
        snprintf(sha + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
    }
    cJSON_AddStringToObject(app, "elf_sha256", sha);

    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON *ota = cJSON_AddObjectToObject(root, "ota");
    cJSON_AddStringToObject(ota, "label", running != NULL ? running->label : "factory");

    cJSON *board = cJSON_AddObjectToObject(root, "board");
    cJSON_AddStringToObject(board, "type", BOARD_TYPE);
    cJSON_AddStringToObject(board, "name", BOARD_NAME);
    cJSON_AddStringToObject(board, "manufacturer", "espressif");
    cJSON_AddStringToObject(board, "ssid", wifi_portal_get_ssid());
    cJSON_AddNumberToObject(board, "rssi", wifi_portal_get_rssi());
    cJSON_AddStringToObject(board, "ip", wifi_portal_get_ip());
    cJSON_AddStringToObject(board, "mac", s_mac_str);

    cJSON *protocol = cJSON_AddObjectToObject(root, "protocol");
    cJSON *features = cJSON_AddObjectToObject(protocol, "features");
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddBoolToObject(features, "mcp_20260728", false);
    cJSON_AddBoolToObject(features, "udp_probe", false);
    cJSON_AddBoolToObject(features, "aec", false);
    cJSON_AddBoolToObject(features, "glyph_push", false);

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return text;
}

/* Returns 0 = ready with ws config, 1 = activation cycle finished (re-query), 2 = failure (retry). */
static int ota_bootstrap_once(char *err, size_t err_size)
{
    char *body = build_ota_body();
    if (body == NULL) {
        snprintf(err, err_size, "无法构建设备信息");
        return 2;
    }
    char *resp = calloc(1, OTA_RESPONSE_MAX);
    if (resp == NULL) {
        cJSON_free(body);
        snprintf(err, err_size, "内存不足");
        return 2;
    }

    const char *ota_url = CONFIG_JARVIS_OTA_URL;
    int status = https_post_json(ota_url, body, resp, OTA_RESPONSE_MAX);
    cJSON_free(body);

    if (status < 0) {
        snprintf(err, err_size, "无法连接小智云端，请检查网络连接");
        free(resp);
        return 2;
    }
    if (status != 200) {
        snprintf(err, err_size, "小智云端返回异常状态 (HTTP %d)", status);
        free(resp);
        return 2;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        snprintf(err, err_size, "云端响应解析失败");
        return 2;
    }

    cJSON *activation = cJSON_GetObjectItem(root, "activation");
    cJSON *code = cJSON_IsObject(activation) ? cJSON_GetObjectItem(activation, "code") : NULL;
    if (cJSON_IsString(code) && code->valuestring[0] != '\0') {
        cJSON *message = cJSON_GetObjectItem(activation, "message");
        const char *msg = cJSON_IsString(message) ? message->valuestring : "请在 xiaozhi.me 控制台添加设备";
        set_activation_fields(code->valuestring, msg);
        assistant_set_state(ASSISTANT_STATE_ACTIVATION, NULL);
        ESP_LOGW(TAG, "==================== XIAOZHI ACTIVATION ====================");
        ESP_LOGW(TAG, "  Activation code : %s", code->valuestring);
        ESP_LOGW(TAG, "  Message         : %s", msg);
        ESP_LOGW(TAG, "  Open https://xiaozhi.me/ and bind this device with the code above.");
        ESP_LOGW(TAG, "============================================================");
        cJSON_Delete(root);

        char activate_url[200];
        snprintf(activate_url, sizeof(activate_url), "%s%s", ota_url,
                 (ota_url[0] != '\0' && ota_url[strlen(ota_url) - 1] == '/') ? "activate" : "/activate");
        char *act_resp = calloc(1, 1024);
        if (act_resp == NULL) {
            return 1;
        }
        for (int attempt = 0; attempt < 10; ++attempt) {
            vTaskDelay(pdMS_TO_TICKS(3000));
            int st = https_post_json(activate_url, "{}", act_resp, 1024);
            if (st == 200) {
                ESP_LOGI(TAG, "Device activated successfully");
                set_activation_fields(NULL, NULL);
                free(act_resp);
                return 1;
            }
            if (st == 202) {
                ESP_LOGI(TAG, "Waiting for activation in xiaozhi.me console (%d/10)...", attempt + 1);
                continue;
            }
            ESP_LOGW(TAG, "Activation check returned HTTP %d", st);
            break;
        }
        free(act_resp);
        return 1;
    }

    cJSON *websocket = cJSON_GetObjectItem(root, "websocket");
    cJSON *url = cJSON_GetObjectItem(websocket, "url");
    if (cJSON_IsObject(websocket) && cJSON_IsString(url) && url->valuestring[0] != '\0') {
        strlcpy(s_ws_url, url->valuestring, sizeof(s_ws_url));
        cJSON *token = cJSON_GetObjectItem(websocket, "token");
        if (cJSON_IsString(token)) {
            strlcpy(s_ws_token, token->valuestring, sizeof(s_ws_token));
        } else {
            s_ws_token[0] = '\0';
        }
        cJSON *version = cJSON_GetObjectItem(websocket, "version");
        s_ws_protocol_version = cJSON_IsNumber(version) ? version->valueint : 1;
        if (s_ws_protocol_version < 1 || s_ws_protocol_version > 3) {
            s_ws_protocol_version = 1;
        }
        set_activation_fields(NULL, NULL);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(s_st.ws_url, s_ws_url, sizeof(s_st.ws_url));
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "Cloud config ready: websocket=%s protocol=%d token=%s",
                 s_ws_url, s_ws_protocol_version, s_ws_token[0] != '\0' ? "yes" : "no");
        cJSON_Delete(root);
        return 0;
    }

    cJSON_Delete(root);
    snprintf(err, err_size, "云端未下发 WebSocket 配置，请确认设备已绑定小智账号");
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
    int sent = esp_websocket_client_send_text(s_ws, text, (int)strlen(text), pdMS_TO_TICKS(3000));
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

static bool parse_volume_command(const char *text, local_cmd_kind_t *kind, int *value)
{
    static const char *const up[] = {
        "大点声", "大声点", "声音大一点", "声音大点", "音量调大", "调大音量", "音量增大", "音量大点", "调高音量", "声音调大",
    };
    static const char *const down[] = {
        "小点声", "小声点", "声音小一点", "声音小点", "音量调小", "调小音量", "音量减小", "音量小点", "调低音量", "声音调小",
    };
    static const char *const mute[] = {"静音", "关闭声音", "音量最小", "音量调到最小"};
    static const char *const max[] = {"最大音量", "音量最大", "音量调到最大"};

    for (size_t i = 0; i < sizeof(max) / sizeof(max[0]); ++i) {
        if (strstr(text, max[i]) != NULL) {
            *kind = LC_VOL_SET;
            *value = 100;
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(mute) / sizeof(mute[0]); ++i) {
        if (strstr(text, mute[i]) != NULL) {
            *kind = LC_VOL_SET;
            *value = 0;
            return true;
        }
    }
    const char *p = strstr(text, "音量");
    if (p != NULL) {
        const char *q = p;
        while (*q != '\0' && (*q < '0' || *q > '9')) {
            q++;
        }
        if (*q >= '0' && *q <= '9') {
            int v = atoi(q);
            if (v >= 0 && v <= 100) {
                *kind = LC_VOL_SET;
                *value = v;
                return true;
            }
        }
    }
    for (size_t i = 0; i < sizeof(up) / sizeof(up[0]); ++i) {
        if (strstr(text, up[i]) != NULL) {
            *kind = LC_VOL_UP;
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(down) / sizeof(down[0]); ++i) {
        if (strstr(text, down[i]) != NULL) {
            *kind = LC_VOL_DOWN;
            return true;
        }
    }
    return false;
}

/* Matches STT text against local music/volume commands. Returns true when the
 * turn should be handled locally (cloud LLM reply is aborted). */
static bool queue_local_command(const char *text)
{
    if (text == NULL || s_evt_q == NULL) {
        return false;
    }
    char name[MUSIC_TRACK_NAME_MAX] = {0};
    music_intent_t mi = music_player_parse_stt(text, name, sizeof(name));
    local_cmd_kind_t kind = LC_NONE;
    int value = 0;
    switch (mi) {
    case MUSIC_INTENT_PLAY: kind = LC_MUSIC_PLAY; break;
    case MUSIC_INTENT_PLAY_SONG: kind = LC_MUSIC_PLAY_SONG; break;
    case MUSIC_INTENT_PAUSE: kind = LC_MUSIC_PAUSE; break;
    case MUSIC_INTENT_RESUME: kind = LC_MUSIC_RESUME; break;
    case MUSIC_INTENT_STOP: kind = LC_MUSIC_STOP; break;
    case MUSIC_INTENT_NEXT: kind = LC_MUSIC_NEXT; break;
    case MUSIC_INTENT_PREV: kind = LC_MUSIC_PREV; break;
    default: break;
    }
    if (kind == LC_NONE && !parse_volume_command(text, &kind, &value)) {
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_local_cmd.kind = kind;
    s_local_cmd.value = value;
    strlcpy(s_local_cmd.name, name, sizeof(s_local_cmd.name));
    xSemaphoreGive(s_lock);

    uint8_t ev = EVENT_LOCAL_CMD;
    xQueueSend(s_evt_q, &ev, 0);
    ESP_LOGI(TAG, "STT \"%s\" matched local command %d", text, (int)kind);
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
                                             (int)(sizeof(binary_protocol2_t) + len), pdMS_TO_TICKS(1000));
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
                                             (int)(sizeof(binary_protocol3_t) + len), pdMS_TO_TICKS(1000));
    } else {
        sent = esp_websocket_client_send_bin(s_ws, (const char *)opus, (int)len, pdMS_TO_TICKS(1000));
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
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_ws_connected = false;
        s_st.ws_connected = false;
        xSemaphoreGive(s_lock);
        xEventGroupSetBits(s_ws_events, WS_EVT_ERROR | WS_EVT_CLOSED);
        break;
    }

    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
        ESP_LOGW(TAG, "WebSocket closed");
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_ws_connected = false;
        s_st.ws_connected = false;
        xSemaphoreGive(s_lock);
        xEventGroupSetBits(s_ws_events, WS_EVT_CLOSED);
        break;

    default:
        break;
    }
}

static void ws_close_client(void)
{
    if (s_ws != NULL) {
        esp_websocket_client_close(s_ws, pdMS_TO_TICKS(300));
        esp_websocket_client_stop(s_ws);
        esp_websocket_client_destroy(s_ws);
        s_ws = NULL;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ws_connected = false;
    s_st.ws_connected = false;
    s_session_id[0] = '\0';
    s_tts_accepting = false;
    s_tts_finished = false;
    xSemaphoreGive(s_lock);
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
        .buffer_size = 8192,
        .task_stack = 8192,
        .task_prio = 5,
        .network_timeout_ms = 10000,
        .reconnect_timeout_ms = 5000,
        .disable_auto_reconnect = true,
        .enable_close_reconnect = false,
        .ping_interval_sec = 10,
        .pingpong_timeout_sec = 25,
        .user_agent = s_user_agent,
    };

    s_ws = esp_websocket_client_init(&cfg);
    if (s_ws == NULL) {
        snprintf(err, err_size, "创建语音连接失败");
        return false;
    }
    esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    if (esp_websocket_client_start(s_ws) != ESP_OK) {
        snprintf(err, err_size, "启动语音连接失败");
        ws_close_client();
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(s_ws_events, WS_EVT_CONNECTED | WS_EVT_ERROR | WS_EVT_CLOSED,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(12000));
    if (!(bits & WS_EVT_CONNECTED)) {
        snprintf(err, err_size, "无法连接小智语音服务，请检查网络");
        ws_close_client();
        return false;
    }

    char hello[320];
    snprintf(hello, sizeof(hello),
             "{\"type\":\"hello\",\"version\":%d,\"features\":{\"mcp\":true,\"aec\":false,\"glyph_push\":false},"
             "\"transport\":\"websocket\",\"audio_params\":{\"format\":\"opus\",\"sample_rate\":16000,"
             "\"channels\":1,\"frame_duration\":60}}",
             s_ws_protocol_version);
    ESP_LOGI(TAG, ">> %s", hello);
    if (!ws_send_text(hello)) {
        snprintf(err, err_size, "发送握手消息失败");
        ws_close_client();
        return false;
    }

    bits = xEventGroupWaitBits(s_ws_events, WS_EVT_HELLO | WS_EVT_ERROR | WS_EVT_CLOSED,
                               pdFALSE, pdFALSE, pdMS_TO_TICKS(12000));
    if (!(bits & WS_EVT_HELLO)) {
        snprintf(err, err_size, "等待云端握手超时，请稍后重试");
        ws_close_client();
        return false;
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
    uint8_t ev = EVENT_WAKE_WORD;
    if (s_evt_q != NULL) {
        xQueueSend(s_evt_q, &ev, 0);
    }
}

static bool start_capture_listening(bool auto_mode)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_tts_accepting = false;
    s_tts_finished = false;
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
    const int64_t deadline = esp_timer_get_time() + 2000000;
    while (!audio_playback_drained() && esp_timer_get_time() < deadline) {
        vTaskDelay(pdMS_TO_TICKS(20));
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
    s_tts_accepting = false;
    s_tts_finished = false;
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
    s_tts_accepting = false;
    s_tts_finished = false;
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
    s_tts_accepting = false;
    s_tts_finished = false;
    xSemaphoreGive(s_lock);

    /* Small gap so the I2S DMA tail and the room echo die down. */
    vTaskDelay(pdMS_TO_TICKS(180));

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
        vTaskDelay(pdMS_TO_TICKS(10));
        bool raw = gpio_get_level(BOOT_BUTTON_GPIO) == 0;
        if (raw != last_raw) {
            last_raw = raw;
            debounce = 0;
            continue;
        }
        if (++debounce < 2) {
            continue;
        }

        if (raw != pressed) {
            pressed = raw;
            if (pressed) {
                press_start = esp_timer_get_time();
                long_fired = false;
            } else {
                int64_t held = esp_timer_get_time() - press_start;
                if (!long_fired && held >= 40000) {
                    uint8_t ev = EVENT_BUTTON;
                    xQueueSend(s_evt_q, &ev, 0);
                }
            }
        }

        if (pressed && !long_fired && (esp_timer_get_time() - press_start) >= 10000000) {
            long_fired = true;
            ESP_LOGW(TAG, "BOOT long press: entering Wi-Fi configuration mode");
            wifi_portal_forget_and_restart();
            vTaskDelay(pdMS_TO_TICKS(1500));
        }
    }
}

/* Runs the matched local command on the supervisor task (after the cloud
 * session has been closed). */
static void execute_local_command(const local_cmd_t *cmd)
{
    bool ok = false;
    switch (cmd->kind) {
    case LC_MUSIC_PLAY:
        ok = music_player_execute_intent(MUSIC_INTENT_PLAY, NULL);
        break;
    case LC_MUSIC_PLAY_SONG:
        ok = music_player_execute_intent(MUSIC_INTENT_PLAY_SONG, cmd->name);
        break;
    case LC_MUSIC_PAUSE:
        ok = music_player_execute_intent(MUSIC_INTENT_PAUSE, NULL);
        break;
    case LC_MUSIC_RESUME:
        ok = music_player_execute_intent(MUSIC_INTENT_RESUME, NULL);
        break;
    case LC_MUSIC_STOP:
        ok = music_player_execute_intent(MUSIC_INTENT_STOP, NULL);
        break;
    case LC_MUSIC_NEXT:
        ok = music_player_execute_intent(MUSIC_INTENT_NEXT, NULL);
        break;
    case LC_MUSIC_PREV:
        ok = music_player_execute_intent(MUSIC_INTENT_PREV, NULL);
        break;
    case LC_VOL_UP: {
        int v = audio_get_volume() + 10;
        audio_set_volume(v > 100 ? 100 : v);
        ok = true;
        break;
    }
    case LC_VOL_DOWN: {
        int v = audio_get_volume() - 10;
        audio_set_volume(v < 0 ? 0 : v);
        ok = true;
        break;
    }
    case LC_VOL_SET:
        audio_set_volume(cmd->value);
        ok = true;
        break;
    default:
        break;
    }
    if (cmd->kind == LC_MUSIC_PLAY_SONG) {
        ESP_LOGI(TAG, "Local command %d (\"%s\") -> %s", (int)cmd->kind, cmd->name, ok ? "ok" : "failed");
    } else {
        ESP_LOGI(TAG, "Local command %d -> %s", (int)cmd->kind, ok ? "ok" : "failed");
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
        uint8_t ev = 0;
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
        if (state == ASSISTANT_STATE_THINKING && (esp_timer_get_time() - thinking_since) > 25000000LL) {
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

        if (ev == EVENT_LOCAL_CMD) {
            local_cmd_t cmd;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            cmd = s_local_cmd;
            s_local_cmd.kind = LC_NONE;
            xSemaphoreGive(s_lock);
            if (cmd.kind != LC_NONE) {
                ws_send_abort();
                end_conversation();
                execute_local_command(&cmd);
            }
            continue;
        }

        if (ev == EVENT_WAKE_WORD) {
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
    s_evt_q = xQueueCreate(8, sizeof(uint8_t));
    if (xTaskCreate(button_task, "boot_button", 3072, NULL, 6, NULL) != pdPASS ||
        xTaskCreate(assistant_task, "assistant", 16384, NULL, 6, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create assistant tasks");
    }
}
