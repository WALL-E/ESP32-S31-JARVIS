#include "web_ui.h"
#include "assistant.h"
#include "music_player.h"
#include "wifi_portal.h"

#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"

static const char *TAG = "web_ui";

#define WEB_UI_MAX_HANDLERS 14
#define WEB_UI_STACK_SIZE 10240
#define WEB_SCAN_MAX_RESULTS 40
#define WEB_BODY_MAX 1024
#define WEB_MUSIC_BODY_MAX 256
#define WEB_SSID_MAX 33

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

static bool s_config_mode;
static httpd_handle_t s_server;

/* ------------------------------------------------------------------------- */
/* HTTP response helpers                                                     */
/* ------------------------------------------------------------------------- */

static esp_err_t send_json_root(httpd_req_t *req, const char *status, cJSON *root)
{
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == nullptr) {
        return httpd_resp_send_500(req);
    }
    if (status != NULL) {
        httpd_resp_set_status(req, status);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return err;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *root)
{
    return send_json_root(req, NULL, root);
}

static esp_err_t send_error(httpd_req_t *req, const char *status, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", message);
    return send_json_root(req, status, root);
}

static esp_err_t send_ok_message(httpd_req_t *req, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", message);
    return send_json(req, root);
}

static int read_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (req->content_len <= 0 || req->content_len >= buf_size) {
        return -1;
    }
    size_t received = 0;
    const size_t total = req->content_len;
    while (received < total) {
        int n = httpd_req_recv(req, buf + received, total - received);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        received += (size_t)n;
    }
    buf[received] = '\0';
    return (int)received;
}

/* Reads and parses a JSON body; on failure sends the error response and
 * returns its esp_err_t, otherwise stores the parsed object in *out (caller
 * owns it). */
static esp_err_t read_json_body(httpd_req_t *req, char *buf, size_t buf_size, cJSON **out)
{
    *out = NULL;
    if (read_body(req, buf, buf_size) < 0) {
        return send_error(req, "400 Bad Request", "请求内容无效或过大");
    }
    cJSON *root = cJSON_Parse(buf);
    if (root == NULL) {
        return send_error(req, "400 Bad Request", "请求不是有效的 JSON");
    }
    *out = root;
    return ESP_OK;
}

/* ------------------------------------------------------------------------- */
/* Static page / device status                                               */
/* ------------------------------------------------------------------------- */

static esp_err_t index_get_handler(httpd_req_t *req)
{
    size_t len = (size_t)(index_html_end - index_html_start);
    while (len > 0 && index_html_start[len - 1] == '\0') {
        len--;
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_send(req, index_html_start, (ssize_t)len);
}

static esp_err_t status_get_handler(httpd_req_t *req)
{
    assistant_status_t st;
    assistant_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "mode", s_config_mode ? "config" : "station");
    cJSON_AddStringToObject(root, "device_name", st.device_name);
    cJSON_AddStringToObject(root, "ap_ssid", st.ap_ssid);
    cJSON_AddStringToObject(root, "fw_version", st.fw_version);
    cJSON_AddStringToObject(root, "ip", st.ip);
    cJSON_AddStringToObject(root, "state", st.state_text);
    cJSON_AddStringToObject(root, "wifi_ssid", st.wifi_ssid);
    cJSON_AddNumberToObject(root, "rssi", st.rssi);
    cJSON_AddBoolToObject(root, "ws_connected", st.ws_connected);
    cJSON_AddStringToObject(root, "activation_code", st.activation_code);
    cJSON_AddStringToObject(root, "activation_message", st.activation_message);
    cJSON_AddStringToObject(root, "last_user_text", st.last_user_text);
    cJSON_AddStringToObject(root, "last_assistant_text", st.last_assistant_text);
    cJSON_AddStringToObject(root, "last_error", st.last_error);
    cJSON_AddStringToObject(root, "ws_url", st.ws_url);
    cJSON_AddNumberToObject(root, "free_heap", st.free_heap);
    cJSON_AddNumberToObject(root, "min_free_heap", st.min_free_heap);
    cJSON_AddNumberToObject(root, "uptime_ms", (double)(esp_timer_get_time() / 1000));
    return send_json(req, root);
}

/* ------------------------------------------------------------------------- */
/* Wi-Fi scan                                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    char ssid[WEB_SSID_MAX];
    int8_t rssi;
    bool secure;
} scan_item_t;

static void add_scan_ap(scan_item_t *items, int *item_count, const wifi_ap_record_t *rec)
{
    const char *ssid = (const char *)rec->ssid;
    if (ssid[0] == '\0') {
        return;
    }
    for (int j = 0; j < *item_count; ++j) {
        if (strcmp(items[j].ssid, ssid) == 0) {
            if (rec->rssi > items[j].rssi) {
                items[j].rssi = rec->rssi;
                items[j].secure = rec->authmode != WIFI_AUTH_OPEN;
            }
            return;
        }
    }
    if (*item_count >= WEB_SCAN_MAX_RESULTS) {
        return;
    }
    scan_item_t *item = &items[*item_count];
    strlcpy(item->ssid, ssid, sizeof(item->ssid));
    item->rssi = rec->rssi;
    item->secure = rec->authmode != WIFI_AUTH_OPEN;
    (*item_count)++;
}

/* Sort strongest first (insertion sort; at most WEB_SCAN_MAX_RESULTS entries). */
static void sort_scan_items(scan_item_t *items, int item_count)
{
    for (int i = 1; i < item_count; ++i) {
        scan_item_t key = items[i];
        int j = i - 1;
        while (j >= 0 && items[j].rssi < key.rssi) {
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = key;
    }
}

static esp_err_t scan_get_handler(httpd_req_t *req)
{
    if (!s_config_mode) {
        return send_error(req, "409 Conflict", "设备已联网，配网扫描仅在配网模式下可用");
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {.active = {.min = 40, .max = 120}},
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
        return send_error(req, "500 Internal Server Error", "Wi-Fi 扫描失败，请稍后重试");
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count > WEB_SCAN_MAX_RESULTS) {
        count = WEB_SCAN_MAX_RESULTS;
    }
    wifi_ap_record_t *records = calloc(count > 0 ? count : 1, sizeof(wifi_ap_record_t));
    scan_item_t *items = calloc(WEB_SCAN_MAX_RESULTS, sizeof(scan_item_t));
    int item_count = 0;

    if (records != NULL && items != NULL) {
        uint16_t got = count;
        if (got > 0) {
            esp_wifi_scan_get_ap_records(&got, records);
        }
        for (int i = 0; i < got; ++i) {
            add_scan_ap(items, &item_count, &records[i]);
        }
        sort_scan_items(items, item_count);
    }

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *nets = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < item_count; ++i) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", items[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", items[i].rssi);
        cJSON_AddBoolToObject(item, "secure", items[i].secure);
        cJSON_AddItemToArray(nets, item);
    }
    free(records);
    free(items);
    return send_json(req, root);
}

/* ------------------------------------------------------------------------- */
/* Wi-Fi configuration                                                       */
/* ------------------------------------------------------------------------- */

/* Returns NULL when credentials are valid, otherwise a user-facing reason. */
static const char *validate_wifi_credentials(const char *ssid, const char *password)
{
    size_t ssid_len = strlen(ssid);
    size_t pass_len = strlen(password);
    if (ssid_len == 0 || ssid_len > 32) {
        return "WiFi 名称长度必须为 1-32 个字符";
    }
    if (pass_len > 64 || (pass_len > 0 && pass_len < 8)) {
        return "WiFi 密码应为 8-64 位（开放网络请留空）";
    }
    if (pass_len == 64) {
        /* 64-char PSKs must be hexadecimal. */
        for (size_t i = 0; i < pass_len; ++i) {
            char c = password[i];
            bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) {
                return "64 位 WiFi 密码必须为十六进制";
            }
        }
    }
    return NULL;
}

static esp_err_t wifi_post_handler(httpd_req_t *req)
{
    char body[WEB_BODY_MAX];
    cJSON *root = NULL;
    esp_err_t err = read_json_body(req, body, sizeof(body), &root);
    if (err != ESP_OK) {
        return err;
    }
    cJSON *ssid_item = cJSON_GetObjectItem(root, "ssid");
    cJSON *pass_item = cJSON_GetObjectItem(root, "password");
    if (!cJSON_IsString(ssid_item) || !cJSON_IsString(pass_item)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "缺少 WiFi 名称或密码字段");
    }

    const char *problem = validate_wifi_credentials(ssid_item->valuestring, pass_item->valuestring);
    if (problem != NULL) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", problem);
    }

    err = wifi_portal_save_and_restart(ssid_item->valuestring, pass_item->valuestring);
    cJSON_Delete(root);
    if (err != ESP_OK) {
        return send_error(req, "500 Internal Server Error", "保存 WiFi 配置失败，请重试");
    }
    return send_ok_message(req, "WiFi 已保存，设备正在重启并连接");
}

static esp_err_t forget_post_handler(httpd_req_t *req)
{
    esp_err_t err = send_ok_message(req, "正在清除 WiFi 配置并进入配网模式");
    wifi_portal_forget_and_restart();
    return err;
}

/* ------------------------------------------------------------------------- */
/* Music API                                                                 */
/* ------------------------------------------------------------------------- */

static const char *music_state_text(music_state_t st)
{
    switch (st) {
    case MUSIC_STATE_PLAYING: return "playing";
    case MUSIC_STATE_PAUSED: return "paused";
    default: return "idle";
    }
}

static esp_err_t music_status_get_handler(httpd_req_t *req)
{
    music_status_t ms;
    music_player_get_status(&ms);
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "mounted", ms.mounted);
    cJSON_AddNumberToObject(root, "track_count", ms.track_count);
    cJSON_AddNumberToObject(root, "current_index", ms.current_index);
    cJSON_AddStringToObject(root, "current_name", ms.current_name);
    cJSON_AddStringToObject(root, "state", music_state_text(ms.state));
    cJSON_AddBoolToObject(root, "paused_by_voice", ms.paused_by_voice);
    cJSON_AddNumberToObject(root, "position_ms", ms.position_ms);
    cJSON_AddNumberToObject(root, "duration_ms", ms.duration_ms);
    cJSON_AddNumberToObject(root, "source_rate", ms.source_rate);
    cJSON_AddNumberToObject(root, "volume", ms.volume);
    return send_json(req, root);
}

typedef struct {
    const char *name;
    bool (*run)(void);
} music_action_t;

static const music_action_t s_music_actions[] = {
    {"play", music_player_play},
    {"pause", music_player_pause},
    {"resume", music_player_resume},
    {"stop", music_player_stop},
    {"next", music_player_next},
    {"prev", music_player_prev},
    {"toggle", music_player_toggle},
};

static const music_action_t *find_music_action(const char *action)
{
    for (size_t i = 0; i < sizeof(s_music_actions) / sizeof(s_music_actions[0]); ++i) {
        if (strcmp(s_music_actions[i].name, action) == 0) {
            return &s_music_actions[i];
        }
    }
    return NULL;
}

static esp_err_t music_control_post_handler(httpd_req_t *req)
{
    char body[WEB_MUSIC_BODY_MAX];
    cJSON *root = NULL;
    esp_err_t err = read_json_body(req, body, sizeof(body), &root);
    if (err != ESP_OK) {
        return err;
    }
    cJSON *act = cJSON_GetObjectItem(root, "action");
    if (!cJSON_IsString(act)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "缺少 action 字段");
    }

    bool ok = false;
    if (strcmp(act->valuestring, "play_index") == 0) {
        cJSON *idx = cJSON_GetObjectItem(root, "index");
        ok = cJSON_IsNumber(idx) && music_player_play_index(idx->valueint);
    } else {
        const music_action_t *action = find_music_action(act->valuestring);
        if (action == NULL) {
            cJSON_Delete(root);
            return send_error(req, "400 Bad Request", "不支持的 action");
        }
        ok = action->run();
    }
    cJSON_Delete(root);
    if (!ok) {
        return send_error(req, "409 Conflict", "操作未执行：U 盘未挂载、没有歌曲或当前状态不允许");
    }
    return music_status_get_handler(req);
}

/* ------------------------------------------------------------------------- */
/* Fallback / server lifecycle                                               */
/* ------------------------------------------------------------------------- */

static esp_err_t fallback_get_handler(httpd_req_t *req)
{
    if (s_config_mode) {
        /* Captive portal probe: send every unknown URL to the setup page. */
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_type(req, "text/plain");
        return httpd_resp_sendstr(req, "Redirecting to JARVIS setup");
    }
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, "Not found");
}

void web_ui_start(void)
{
    if (s_server != NULL) {
        return;
    }
    s_config_mode = wifi_portal_is_config_mode();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = WEB_UI_MAX_HANDLERS;
    config.stack_size = WEB_UI_STACK_SIZE;
    config.lru_purge_enable = true;
    config.uri_match_fn = httpd_uri_match_wildcard;

    esp_err_t err = httpd_start(&s_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start web server: %s", esp_err_to_name(err));
        s_server = NULL;
        return;
    }

    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = index_get_handler, .user_ctx = NULL},
        {.uri = "/api/status", .method = HTTP_GET, .handler = status_get_handler, .user_ctx = NULL},
        {.uri = "/api/scan", .method = HTTP_GET, .handler = scan_get_handler, .user_ctx = NULL},
        {.uri = "/api/wifi", .method = HTTP_POST, .handler = wifi_post_handler, .user_ctx = NULL},
        {.uri = "/api/wifi/forget", .method = HTTP_POST, .handler = forget_post_handler, .user_ctx = NULL},
        {.uri = "/api/music", .method = HTTP_GET, .handler = music_status_get_handler, .user_ctx = NULL},
        {.uri = "/api/music/control", .method = HTTP_POST, .handler = music_control_post_handler, .user_ctx = NULL},
        {.uri = "/*", .method = HTTP_GET, .handler = fallback_get_handler, .user_ctx = NULL},
    };
    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); ++i) {
        httpd_register_uri_handler(s_server, &routes[i]);
    }
    ESP_LOGI(TAG, "Web UI started (%s mode)", s_config_mode ? "captive portal" : "dashboard");
}

bool web_ui_is_config_mode(void)
{
    return s_config_mode;
}
