#include "ota_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board_config.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "ota";

#define OTA_RESPONSE_MAX         4096
#define OTA_ACTIVATE_RESP_MAX    1024
#define OTA_HTTP_TIMEOUT_MS      12000
#define OTA_ACTIVATE_ATTEMPTS    10
#define OTA_ACTIVATE_INTERVAL_MS 3000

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

/* Returns the HTTP status code, or -1 on transport error. */
static int https_post_json(const ota_device_info_t *dev, const char *url, const char *body,
                           char *resp, size_t resp_size)
{
    http_resp_ctx_t ctx = {.buf = resp, .cap = resp_size, .len = 0};
    if (resp_size > 0) {
        resp[0] = '\0';
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = OTA_HTTP_TIMEOUT_MS,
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
    esp_http_client_set_header(client, "Device-Id", dev->mac);
    esp_http_client_set_header(client, "Client-Id", dev->uuid);
    esp_http_client_set_header(client, "Activation-Version", "1");
    esp_http_client_set_header(client, "Accept-Language", "zh-CN");
    esp_http_client_set_header(client, "User-Agent", dev->user_agent);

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

static char *build_ota_body(const ota_device_info_t *dev)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }
    cJSON_AddNumberToObject(root, "version", 2);
    cJSON_AddStringToObject(root, "language", "zh-CN");
    cJSON_AddNumberToObject(root, "flash_size", (double)dev->flash_size);
    char heap_str[24];
    snprintf(heap_str, sizeof(heap_str), "%u", (unsigned)esp_get_minimum_free_heap_size());
    cJSON_AddStringToObject(root, "minimum_free_heap_size", heap_str);
    cJSON_AddStringToObject(root, "mac_address", dev->mac);
    cJSON_AddStringToObject(root, "uuid", dev->uuid);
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
    cJSON_AddStringToObject(board, "ssid", dev->wifi_ssid != NULL ? dev->wifi_ssid : "");
    cJSON_AddNumberToObject(board, "rssi", dev->wifi_rssi);
    cJSON_AddStringToObject(board, "ip", dev->wifi_ip != NULL ? dev->wifi_ip : "");
    cJSON_AddStringToObject(board, "mac", dev->mac);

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

ota_fetch_result_t ota_client_fetch(const ota_device_info_t *dev,
                                    const char *ota_url,
                                    ota_ws_info_t *ws_out,
                                    char *act_code, size_t act_code_size,
                                    char *act_message, size_t act_message_size,
                                    char *err, size_t err_size)
{
    if (act_code != NULL && act_code_size > 0) {
        act_code[0] = '\0';
    }
    if (act_message != NULL && act_message_size > 0) {
        act_message[0] = '\0';
    }
    if (err != NULL && err_size > 0) {
        err[0] = '\0';
    }

    char *body = build_ota_body(dev);
    if (body == NULL) {
        snprintf(err, err_size, "无法构建设备信息");
        return OTA_FETCH_ERROR;
    }
    char *resp = calloc(1, OTA_RESPONSE_MAX);
    if (resp == NULL) {
        cJSON_free(body);
        snprintf(err, err_size, "内存不足");
        return OTA_FETCH_ERROR;
    }

    int status = https_post_json(dev, ota_url, body, resp, OTA_RESPONSE_MAX);
    cJSON_free(body);
    if (status < 0) {
        snprintf(err, err_size, "无法连接小智云端，请检查网络连接");
        free(resp);
        return OTA_FETCH_ERROR;
    }
    if (status != 200) {
        snprintf(err, err_size, "小智云端返回异常状态 (HTTP %d)", status);
        free(resp);
        return OTA_FETCH_ERROR;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (root == NULL) {
        snprintf(err, err_size, "云端响应解析失败");
        return OTA_FETCH_ERROR;
    }

    cJSON *activation = cJSON_GetObjectItem(root, "activation");
    cJSON *code = cJSON_IsObject(activation) ? cJSON_GetObjectItem(activation, "code") : NULL;
    if (cJSON_IsString(code) && code->valuestring[0] != '\0') {
        cJSON *message = cJSON_GetObjectItem(activation, "message");
        const char *msg = cJSON_IsString(message) ? message->valuestring : "请在 xiaozhi.me 控制台添加设备";
        if (act_code != NULL && act_code_size > 0) {
            snprintf(act_code, act_code_size, "%s", code->valuestring);
        }
        if (act_message != NULL && act_message_size > 0) {
            snprintf(act_message, act_message_size, "%s", msg);
        }
        cJSON_Delete(root);
        return OTA_FETCH_ACTIVATION;
    }

    cJSON *websocket = cJSON_GetObjectItem(root, "websocket");
    cJSON *url = cJSON_IsObject(websocket) ? cJSON_GetObjectItem(websocket, "url") : NULL;
    if (cJSON_IsObject(websocket) && cJSON_IsString(url) && url->valuestring[0] != '\0') {
        snprintf(ws_out->url, sizeof(ws_out->url), "%s", url->valuestring);
        cJSON *token = cJSON_GetObjectItem(websocket, "token");
        if (cJSON_IsString(token)) {
            snprintf(ws_out->token, sizeof(ws_out->token), "%s", token->valuestring);
        } else {
            ws_out->token[0] = '\0';
        }
        cJSON *version = cJSON_GetObjectItem(websocket, "version");
        int protocol = cJSON_IsNumber(version) ? version->valueint : 1;
        if (protocol < 1 || protocol > 3) {
            protocol = 1;
        }
        ws_out->protocol_version = protocol;
        cJSON_Delete(root);
        return OTA_FETCH_READY;
    }

    cJSON_Delete(root);
    snprintf(err, err_size, "云端未下发 WebSocket 配置，请确认设备已绑定小智账号");
    return OTA_FETCH_ERROR;
}

bool ota_client_wait_activation(const ota_device_info_t *dev, const char *ota_url)
{
    char activate_url[200];
    snprintf(activate_url, sizeof(activate_url), "%s%s", ota_url,
             (ota_url[0] != '\0' && ota_url[strlen(ota_url) - 1] == '/') ? "activate" : "/activate");

    char *resp = calloc(1, OTA_ACTIVATE_RESP_MAX);
    if (resp == NULL) {
        return false;
    }
    bool activated = false;
    for (int attempt = 0; attempt < OTA_ACTIVATE_ATTEMPTS; ++attempt) {
        vTaskDelay(pdMS_TO_TICKS(OTA_ACTIVATE_INTERVAL_MS));
        int status = https_post_json(dev, activate_url, "{}", resp, OTA_ACTIVATE_RESP_MAX);
        if (status == 200) {
            activated = true;
            break;
        }
        if (status == 202) {
            ESP_LOGI(TAG, "Waiting for activation in xiaozhi.me console (%d/%d)...",
                     attempt + 1, OTA_ACTIVATE_ATTEMPTS);
            continue;
        }
        ESP_LOGW(TAG, "Activation check returned HTTP %d", status);
        break;
    }
    free(resp);
    return activated;
}
