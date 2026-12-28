#include "wifi_portal.h"
#include "assistant.h"
#include "web_ui.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "wifi_portal";

#define WIFI_NVS_NS         "wifi_cfg"
#define WIFI_NVS_SSID       "ssid"
#define WIFI_NVS_PASSWORD   "password"
#define PORTAL_AP_PREFIX    "JARVIS-"
#define PORTAL_IP           "192.168.4.1"
#define CONNECT_TIMEOUT_MS  20000
#define ASSOC_TIMEOUT_MS    8000
#define JOIN_MAX_ATTEMPTS   3
#define JOIN_POLL_MS        100
#define JOIN_RETRY_DELAY_MS 800
#define AP_STOP_SETTLE_MS   50
#define AP_CHANNEL          6
#define AP_MAX_CONNECTIONS  4
#define SAVE_RESTART_MS     900
#define FORGET_RESTART_MS   250
#define DNS_REPLY_MAX       600
#define DNS_PORT            53
#define DNS_HEADER_LEN      12
#define DNS_TTL_SECONDS     60
#define DNS_ANSWER_LEN      16 /* name pointer + type/class/ttl/rdlen + IPv4 */

static bool s_config_mode = true;
static volatile bool s_got_ip = false;
static volatile bool s_sta_connected = false;
static volatile int s_last_disc_reason = 0;
static bool s_auto_reconnect = false;
static char s_ip[16] = "0.0.0.0";
static char s_ssid[33];
static char s_ap_ssid[40];
static uint8_t s_mac[6];
static esp_netif_t *s_sta_netif;

static esp_err_t load_credentials(char *ssid, size_t ssid_size, char *password, size_t password_size)
{
    nvs_handle_t nvs;
    if (nvs_open(WIFI_NVS_NS, NVS_READONLY, &nvs) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }
    size_t len = ssid_size;
    esp_err_t err = nvs_get_str(nvs, WIFI_NVS_SSID, ssid, &len);
    if (err == ESP_OK) {
        len = password_size;
        err = nvs_get_str(nvs, WIFI_NVS_PASSWORD, password, &len);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            password[0] = '\0';
            err = ESP_OK;
        }
    }
    nvs_close(nvs);
    if (err != ESP_OK || ssid[0] == '\0') {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

static esp_err_t store_credentials(const char *ssid, const char *password)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_str(nvs, WIFI_NVS_SSID, ssid);
    if (err == ESP_OK) {
        err = nvs_set_str(nvs, WIFI_NVS_PASSWORD, password);
    }
    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static esp_err_t erase_credentials(void)
{
    nvs_handle_t nvs;
    esp_err_t err = nvs_open(WIFI_NVS_NS, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }
    esp_err_t e1 = nvs_erase_all(nvs);
    esp_err_t e2 = nvs_commit(nvs);
    nvs_close(nvs);
    return e1 != ESP_OK ? e1 : e2;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS((uintptr_t)arg));
    esp_restart();
}

static void schedule_restart(uint32_t delay_ms)
{
    xTaskCreate(restart_task, "restart", 2048, (void *)(uintptr_t)delay_ms, 5, NULL);
}

esp_err_t wifi_portal_save_and_restart(const char *ssid, const char *password)
{
    esp_err_t err = store_credentials(ssid, password);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Saved Wi-Fi credentials for \"%s\"; restarting", ssid);
        schedule_restart(SAVE_RESTART_MS);
    } else {
        ESP_LOGE(TAG, "Failed to save Wi-Fi credentials: %s", esp_err_to_name(err));
    }
    return err;
}

void wifi_portal_forget_and_restart(void)
{
    ESP_LOGW(TAG, "Clearing saved Wi-Fi credentials and entering configuration mode");
    erase_credentials();
    schedule_restart(FORGET_RESTART_MS);
}

static void handle_wifi_event(int32_t id, void *data)
{
    switch (id) {
    case WIFI_EVENT_STA_START:
        ESP_LOGI(TAG, "Station interface started");
        break;
    case WIFI_EVENT_STA_CONNECTED: {
        const wifi_event_sta_connected_t *ev = (const wifi_event_sta_connected_t *)data;
        s_sta_connected = true;
        if (ev != NULL) {
            ESP_LOGI(TAG, "Associated with \"%.*s\" on channel %d", ev->ssid_len,
                     (const char *)ev->ssid, ev->channel);
        } else {
            ESP_LOGI(TAG, "Associated with access point");
        }
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
        int reason = ev != NULL ? ev->reason : -1;
        s_sta_connected = false;
        s_last_disc_reason = reason;
        s_got_ip = false;
        strlcpy(s_ip, "0.0.0.0", sizeof(s_ip));
        if (!s_config_mode) {
            ESP_LOGW(TAG, "Station disconnected (reason %d)%s", reason,
                     s_auto_reconnect ? "; reconnecting" : "");
            if (s_auto_reconnect) {
                esp_wifi_connect();
            }
        }
        break;
    }
    case WIFI_EVENT_AP_START:
        ESP_LOGI(TAG, "Configuration hotspot started: %s", s_ap_ssid);
        break;
    case WIFI_EVENT_AP_STOP:
        ESP_LOGI(TAG, "Configuration hotspot stopped");
        break;
    default:
        break;
    }
}

static void handle_ip_event(int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_got_ip = true;
        ESP_LOGI(TAG, "Station obtained IP %s", s_ip);
    } else if (id == IP_EVENT_STA_LOST_IP) {
        s_got_ip = false;
        ESP_LOGW(TAG, "Station lost IP address");
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        handle_wifi_event(id, data);
    } else if (base == IP_EVENT) {
        handle_ip_event(id, data);
    }
}

/* ------------------------------------------------------------------------- */
/* Captive DNS: answer every A query with the portal address.                */
/* ------------------------------------------------------------------------- */

/* Returns the offset just past the question section, or -1 if malformed. */
static int dns_question_end(const uint8_t *query, int len)
{
    int pos = DNS_HEADER_LEN;
    while (pos < len && query[pos] != 0) {
        if ((query[pos] & 0xC0) == 0xC0) {
            pos += 2;
            break;
        }
        int label_len = query[pos];
        if (label_len > 63 || pos + 1 + label_len > len) {
            return -1;
        }
        pos += 1 + label_len;
    }
    if (pos < 0 || pos >= len) {
        return -1;
    }
    if (query[pos] == 0) {
        pos += 1;
    }
    if (pos + 4 > len) {
        return -1;
    }
    return pos + 4;
}

/* Builds an A reply pointing the queried name at PORTAL_IP.
 * Returns the reply length, or 0 if the query is malformed or too large. */
static int build_dns_reply(const uint8_t *query, int len, uint8_t *reply, size_t reply_cap)
{
    static const uint8_t k_portal_ip[4] = { 192, 168, 4, 1 }; /* must match PORTAL_IP */
    static const uint8_t k_answer[] = {
        0xC0, 0x0C,                         /* pointer to question name */
        0x00, 0x01,                         /* TYPE A */
        0x00, 0x01,                         /* CLASS IN */
        0x00, 0x00, 0x00, DNS_TTL_SECONDS,  /* TTL */
        0x00, 0x04,                         /* RDLENGTH */
    };
    int question_end = dns_question_end(query, len);
    if (question_end < 0 || (size_t)question_end + DNS_ANSWER_LEN > reply_cap) {
        return 0;
    }

    memcpy(reply, query, (size_t)question_end);
    reply[2] = 0x81; /* QR=1, RD copied */
    reply[3] = 0x80; /* RA=1, RCODE=0 */
    reply[6] = 0x00;
    reply[7] = 0x01; /* ANCOUNT = 1 */
    reply[8] = 0x00;
    reply[9] = 0x00;
    reply[10] = 0x00;
    reply[11] = 0x00;

    int p = question_end;
    memcpy(reply + p, k_answer, sizeof(k_answer));
    p += (int)sizeof(k_answer);
    memcpy(reply + p, k_portal_ip, sizeof(k_portal_ip));
    p += (int)sizeof(k_portal_ip);
    return p;
}

static void dns_server_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Failed to create captive DNS socket");
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "Failed to bind captive DNS socket");
        close(sock);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "Captive DNS listening on %s:%d", PORTAL_IP, DNS_PORT);

    uint8_t query[512];
    uint8_t reply[DNS_REPLY_MAX];
    for (;;) {
        struct sockaddr_in client;
        socklen_t client_len = sizeof(client);
        int n = recvfrom(sock, query, sizeof(query), 0, (struct sockaddr *)&client, &client_len);
        if (n < DNS_HEADER_LEN) {
            continue;
        }
        int reply_len = build_dns_reply(query, n, reply, sizeof(reply));
        if (reply_len > 0) {
            sendto(sock, reply, (size_t)reply_len, 0, (struct sockaddr *)&client, client_len);
        }
    }
}

static void start_captive_dns(void)
{
    static bool started = false;
    if (!started) {
        started = true;
        xTaskCreate(dns_server_task, "captive_dns", 4096, NULL, 3, NULL);
    }
}

/* ------------------------------------------------------------------------- */
/* Wi-Fi configuration helpers                                               */
/* ------------------------------------------------------------------------- */

static esp_err_t apply_sta_config(const char *ssid, const char *password)
{
    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, password, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;
    sta_cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    sta_cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    return esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
}

static esp_err_t apply_ap_config(void)
{
    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = AP_CHANNEL;
    ap_cfg.ap.max_connection = AP_MAX_CONNECTIONS;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
}

static void enter_config_mode(const char *reason)
{
    ESP_LOGI(TAG, "Wi-Fi configuration mode: join \"%s\" and open http://%s/", s_ap_ssid, PORTAL_IP);
    start_captive_dns();
    assistant_set_state(ASSISTANT_STATE_WIFI_CONFIG, reason);
    web_ui_start();
}

/* Puts the connection bookkeeping into configuration-hotspot state. */
static void enter_ap_state(void)
{
    s_config_mode = true;
    s_auto_reconnect = false;
    s_got_ip = false;
    s_sta_connected = false;
    strlcpy(s_ip, PORTAL_IP, sizeof(s_ip));
}

/* Brings up APSTA with the configuration hotspot applied. When switching from
 * station mode, stop the station interface first to avoid driver races. */
static void start_wifi_ap(bool from_station)
{
    if (from_station) {
        esp_wifi_disconnect();
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_stop());
        vTaskDelay(pdMS_TO_TICKS(AP_STOP_SETTLE_MS));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK_WITHOUT_ABORT(apply_ap_config());
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
}

/* Resets station bookkeeping before applying a saved network. */
static void reset_station_state(void)
{
    s_config_mode = false;
    s_auto_reconnect = false;
    s_got_ip = false;
    s_sta_connected = false;
    s_last_disc_reason = 0;
}

/* Called after a saved network could not be joined: restart Wi-Fi as AP+STA
 * with the configuration hotspot parameters applied before starting. */
static void start_config_ap(const char *reason)
{
    enter_ap_state();
    start_wifi_ap(true);
    enter_config_mode(reason);
}

static bool join_auth_failed(int reason)
{
    return reason == WIFI_REASON_AUTH_EXPIRE || reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_MIC_FAILURE;
}

static void format_join_failure(char *buf, size_t size, const char *ssid)
{
    int reason = s_last_disc_reason;
    if (s_sta_connected || reason == 0) {
        snprintf(buf, size, "已连接 \"%s\" 但路由器未分配 IP 地址，请检查路由器 DHCP 设置后重试", ssid);
    } else if (join_auth_failed(reason)) {
        snprintf(buf, size, "无法连接 \"%s\"：WiFi 密码错误或认证失败（原因码 %d）", ssid, reason);
    } else if (reason == WIFI_REASON_NO_AP_FOUND) {
        snprintf(buf, size, "找不到 WiFi \"%s\"，请确认名称大小写与信号覆盖", ssid);
    } else {
        snprintf(buf, size, "无法连接 \"%s\"（原因码 %d），请稍后重试", ssid, reason);
    }
}

/* Safety net: if the automatic DHCP start did not happen after association,
 * kick the client manually once the netif is up. */
static void ensure_dhcp_client_started(void)
{
    if (s_sta_netif == NULL) {
        return;
    }
    esp_netif_dhcp_status_t status = ESP_NETIF_DHCP_INIT;
    if (esp_netif_dhcpc_get_status(s_sta_netif, &status) != ESP_OK) {
        return;
    }
    if (status == ESP_NETIF_DHCP_INIT) {
        ESP_LOGW(TAG, "DHCP client still INIT after association; starting it manually");
        esp_err_t err = esp_netif_dhcpc_start(s_sta_netif);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Manual DHCP client start failed: %s", esp_err_to_name(err));
        }
    }
}

/* Assumes Wi-Fi is already started in station mode with the saved config applied. */
static bool try_join_saved_network(const char *ssid)
{
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)CONNECT_TIMEOUT_MS * 1000;

    for (int attempt = 1; attempt <= JOIN_MAX_ATTEMPTS && esp_timer_get_time() < deadline_us; ++attempt) {
        s_last_disc_reason = 0;
        s_got_ip = false;
        s_sta_connected = false;

        ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\" (attempt %d/%d) ...", ssid, attempt, JOIN_MAX_ATTEMPTS);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        }

        const int64_t assoc_deadline_us = esp_timer_get_time() + (int64_t)ASSOC_TIMEOUT_MS * 1000;
        bool assoc_handled = false;
        while (!s_got_ip) {
            int64_t now = esp_timer_get_time();
            if (now >= deadline_us) {
                break;
            }
            if (s_sta_connected) {
                if (!assoc_handled) {
                    assoc_handled = true;
                    ensure_dhcp_client_started();
                }
            } else if (s_last_disc_reason != 0 || now >= assoc_deadline_us) {
                /* Failed association/auth is reported through the disconnect event. */
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(JOIN_POLL_MS));
        }

        if (s_got_ip) {
            ESP_LOGI(TAG, "Joined \"%s\" on attempt %d (IP %s)", ssid, attempt, s_ip);
            strlcpy(s_ssid, ssid, sizeof(s_ssid));
            return true;
        }
        if (s_sta_connected) {
            ESP_LOGW(TAG, "Associated with \"%s\" but DHCP did not complete on attempt %d", ssid, attempt);
        } else {
            ESP_LOGW(TAG, "Join attempt %d failed (disconnect reason %d)", attempt, s_last_disc_reason);
        }
        if (esp_timer_get_time() >= deadline_us) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(JOIN_RETRY_DELAY_MS));
    }
    return false;
}

bool wifi_portal_start(void)
{
    s_sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();

    esp_read_mac(s_mac, ESP_MAC_WIFI_STA);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "%s%02X%02X", PORTAL_AP_PREFIX, s_mac[4], s_mac[5]);

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));

    char ssid[33] = {0};
    char password[65] = {0};
    if (load_credentials(ssid, sizeof(ssid), password, sizeof(password)) == ESP_OK) {
        ESP_LOGI(TAG, "Found saved Wi-Fi \"%s\", joining in station mode", ssid);
        reset_station_state();

        /* Configure first, then start: starting in the default mode and switching
         * afterwards races with the driver's AP startup events. */
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK_WITHOUT_ABORT(apply_sta_config(ssid, password));
        ESP_ERROR_CHECK(esp_wifi_start());
        esp_wifi_set_ps(WIFI_PS_NONE);

        if (try_join_saved_network(ssid)) {
            s_auto_reconnect = true;
            assistant_set_state(ASSISTANT_STATE_BOOT, NULL);
            web_ui_start();
            ESP_LOGI(TAG, "Connected. Dashboard: http://%s/", s_ip);
            return true;
        }

        char reason[160];
        format_join_failure(reason, sizeof(reason), ssid);
        ESP_LOGE(TAG, "%s; falling back to configuration hotspot", reason);
        start_config_ap(reason);
        return false;
    }

    /* No saved credentials: bring up the open configuration hotspot directly. */
    enter_ap_state();
    start_wifi_ap(false);
    enter_config_mode(NULL);
    return false;
}

bool wifi_portal_is_config_mode(void)
{
    return s_config_mode;
}

bool wifi_portal_is_connected(void)
{
    return s_got_ip;
}

const char *wifi_portal_get_ap_ssid(void)
{
    return s_ap_ssid;
}

const char *wifi_portal_get_ip(void)
{
    return s_ip;
}

const char *wifi_portal_get_ssid(void)
{
    return s_ssid;
}

int wifi_portal_get_rssi(void)
{
    if (s_config_mode || !s_got_ip) {
        return 0;
    }
    wifi_ap_record_t info;
    if (esp_wifi_sta_get_ap_info(&info) == ESP_OK) {
        return info.rssi;
    }
    return 0;
}
