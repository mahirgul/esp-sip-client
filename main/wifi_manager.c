#include "wifi_manager.h"
#include "app_config.h"
#include "app_state.h"

#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"

#define TAG "wifi_mgr"
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1
#define MAX_STA_RETRIES    5

static EventGroupHandle_t s_wifi_ev = NULL;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static int s_retry_count = 0;
static bool s_ap_mode = false;
static bool s_dns_running = false;
static char s_ap_ssid[33] = {0};

// Lightweight Captive Portal DNS server: responds to all A queries with 192.168.4.1
static void captive_dns_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "DNS socket create failed");
        s_dns_running = false;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "DNS bind failed");
        close(sock);
        s_dns_running = false;
        vTaskDelete(NULL);
        return;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[512];
    uint8_t resp[512];
    ESP_LOGI(TAG, "Captive portal DNS server started on UDP 53");

    while (s_dns_running) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf), 0, (struct sockaddr *)&client, &clen);
        if (len < 12) continue;

        // Parse end of question section
        int pos = 12;
        while (pos < len && buf[pos] != 0) {
            pos += buf[pos] + 1;
        }
        pos += 5; // null label + QTYPE(2) + QCLASS(2)
        if (pos > len || pos + 16 > (int)sizeof(resp)) continue;

        memcpy(resp, buf, pos);
        // Header flags: Standard response, no error, authoritative
        resp[2] = 0x81;
        resp[3] = 0x80;
        resp[6] = 0x00;
        resp[7] = 0x01; // 1 answer
        resp[8] = 0x00;
        resp[9] = 0x00;
        resp[10] = 0x00;
        resp[11] = 0x00;

        // Answer: pointer to name at 0x0c, type A, class IN, TTL 60s, RDLEN 4, IP 192.168.4.1
        uint8_t ans[16] = {
            0xC0, 0x0C,
            0x00, 0x01,
            0x00, 0x01,
            0x00, 0x00, 0x00, 0x3C,
            0x00, 0x04,
            192, 168, 4, 1
        };
        memcpy(resp + pos, ans, sizeof(ans));
        sendto(sock, resp, pos + sizeof(ans), 0, (struct sockaddr *)&client, clen);
    }

    close(sock);
    ESP_LOGI(TAG, "Captive portal DNS server stopped");
    vTaskDelete(NULL);
}

static void start_mdns(const char *hostname)
{
    mdns_free();
    if (mdns_init() == ESP_OK) {
        const char *hn = (hostname && hostname[0]) ? hostname : "aipbx-box";
        mdns_hostname_set(hn);
        mdns_instance_name_set("AiPBX ESP32 Client");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
        ESP_LOGI(TAG, "mDNS started: http://%s.local", hn);
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!s_ap_mode) {
            esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!s_ap_mode) {
            if (s_retry_count < MAX_STA_RETRIES) {
                s_retry_count++;
                ESP_LOGW(TAG, "Wi-Fi disconnected, retry %d/%d...", s_retry_count, MAX_STA_RETRIES);
                esp_wifi_connect();
            } else {
                xEventGroupSetBits(s_wifi_ev, WIFI_FAIL_BIT);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ip_str[20];
        snprintf(ip_str, sizeof(ip_str), IPSTR, IP2STR(&ev->ip_info.ip));

        wifi_ap_record_t ap_info = {0};
        esp_wifi_sta_get_ap_info(&ap_info);

        static app_config_t s_ev_cfg;
        app_config_get(&s_ev_cfg);

        s_retry_count = 0;
        s_ap_mode = false;
        s_dns_running = false;
        ESP_LOGI(TAG, "Connected to Wi-Fi '%s', IP: %s (RSSI: %d)", s_ev_cfg.wifi_ssid, ip_str, ap_info.rssi);

        start_mdns(s_ev_cfg.hostname);
        app_state_set_net(NET_STATE_STA_CONNECTED, s_ev_cfg.wifi_ssid, ip_str, ap_info.rssi);
        xEventGroupSetBits(s_wifi_ev, WIFI_CONNECTED_BIT);
    }
}

esp_err_t wifi_manager_init(void)
{
    s_wifi_ev = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ap_ssid, sizeof(s_ap_ssid), "AiPBX-Box-%02X%02X", mac[4], mac[5]);

    return ESP_OK;
}

esp_err_t wifi_manager_enter_ap_setup(void)
{
    ESP_LOGW(TAG, "Entering AP Setup Mode: SSID='%s' IP=192.168.4.1", s_ap_ssid);
    s_ap_mode = true;
    esp_wifi_stop();

    // AP+STA mode allows scanning nearby Wi-Fi networks without dropping AP clients
    wifi_config_t ap_cfg = {0};
    strncpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid) - 1);
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    if (!s_dns_running) {
        s_dns_running = true;
        xTaskCreate(captive_dns_task, "captive_dns", 4096, NULL, 4, NULL);
    }

    app_state_set_ap(s_ap_ssid, "192.168.4.1");
    return ESP_OK;
}

esp_err_t wifi_manager_start(void)
{
    app_config_t cfg;
    app_config_get(&cfg);

    if (!app_config_has_wifi(&cfg)) {
        ESP_LOGI(TAG, "No Wi-Fi configured -> starting AP Setup Mode");
        return wifi_manager_enter_ap_setup();
    }

    s_ap_mode = false;
    s_retry_count = 0;
    xEventGroupClearBits(s_wifi_ev, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);

    if (cfg.hostname[0] && s_sta_netif) {
        esp_netif_set_hostname(s_sta_netif, cfg.hostname);
    }

    app_state_set_net(NET_STATE_CONNECTING, cfg.wifi_ssid, "", 0);

    wifi_config_t sta_cfg = {0};
    strncpy((char *)sta_cfg.sta.ssid, cfg.wifi_ssid, sizeof(sta_cfg.sta.ssid) - 1);
    strncpy((char *)sta_cfg.sta.password, cfg.wifi_pass, sizeof(sta_cfg.sta.password) - 1);
    sta_cfg.sta.threshold.authmode = cfg.wifi_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    sta_cfg.sta.pmf_cfg.capable = true;
    sta_cfg.sta.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(
        s_wifi_ev, WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
        pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));

    if (bits & WIFI_CONNECTED_BIT) {
        return ESP_OK;
    }

    ESP_LOGW(TAG, "Failed to connect to '%s' -> falling back to AP Setup Mode", cfg.wifi_ssid);
    return wifi_manager_enter_ap_setup();
}

bool wifi_manager_is_ap_mode(void)
{
    return s_ap_mode;
}

int wifi_manager_scan(wifi_scan_item_t *items, int max_items)
{
    if (!items || max_items <= 0) return 0;

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };

    if (esp_wifi_scan_start(&scan_cfg, true) != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi scan start failed");
        return 0;
    }

    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) return 0;

    uint16_t fetch = ap_num > 20 ? 20 : ap_num;
    wifi_ap_record_t *recs = calloc(fetch, sizeof(wifi_ap_record_t));
    if (!recs) return 0;

    esp_wifi_scan_get_ap_records(&fetch, recs);

    int out_count = 0;
    for (int i = 0; i < fetch && out_count < max_items; i++) {
        if (recs[i].ssid[0] == '\0') continue;
        // Deduplicate SSIDs (keep strongest RSSI)
        bool dup = false;
        for (int j = 0; j < out_count; j++) {
            if (strcmp(items[j].ssid, (const char *)recs[i].ssid) == 0) {
                if (recs[i].rssi > items[j].rssi) items[j].rssi = recs[i].rssi;
                dup = true;
                break;
            }
        }
        if (!dup) {
            strncpy(items[out_count].ssid, (const char *)recs[i].ssid, 32);
            items[out_count].ssid[32] = '\0';
            items[out_count].rssi = recs[i].rssi;
            items[out_count].authmode = recs[i].authmode;
            out_count++;
        }
    }

    free(recs);
    return out_count;
}
