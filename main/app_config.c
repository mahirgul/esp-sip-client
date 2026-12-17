#include "app_config.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "sdkconfig.h"

#define TAG "app_config"
#define NVS_NAMESPACE "aipbx_cfg"

#ifdef CONFIG_DEFAULT_WIFI_SSID
#define DEFAULT_WIFI_SSID CONFIG_DEFAULT_WIFI_SSID
#else
#define DEFAULT_WIFI_SSID ""
#endif

#ifdef CONFIG_DEFAULT_WIFI_PASS
#define DEFAULT_WIFI_PASS CONFIG_DEFAULT_WIFI_PASS
#else
#define DEFAULT_WIFI_PASS ""
#endif

#ifdef CONFIG_DEFAULT_WEB_PASS
#define DEFAULT_WEB_PASS CONFIG_DEFAULT_WEB_PASS
#else
#define DEFAULT_WEB_PASS "admin"
#endif

static app_config_t s_cfg;
static SemaphoreHandle_t s_mutex = NULL;

static void set_defaults(app_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    strncpy(cfg->wifi_ssid, DEFAULT_WIFI_SSID, sizeof(cfg->wifi_ssid) - 1);
    strncpy(cfg->wifi_pass, DEFAULT_WIFI_PASS, sizeof(cfg->wifi_pass) - 1);
    strncpy(cfg->hostname, "aipbx-box", sizeof(cfg->hostname) - 1);
    strncpy(cfg->web_pass, DEFAULT_WEB_PASS, sizeof(cfg->web_pass) - 1);

    cfg->conn_mode = CONN_MODE_SIP;
    cfg->wss_insecure = false;
    cfg->sip_port = 5060;
    strncpy(cfg->sip_display_name, "AiPBX Box", sizeof(cfg->sip_display_name) - 1);
    strncpy(cfg->sip_codec, "PCMA", sizeof(cfg->sip_codec) - 1);
    cfg->sip_auto_answer = false;
    cfg->speaker_volume = 75;
    cfg->mic_gain = 60;
    cfg->screen_brightness = 80;
    cfg->screen_timeout_sec = 30;
    cfg->dial_hold_sec = 1;
}

static void read_str(nvs_handle_t h, const char *key, char *dst, size_t dst_len)
{
    size_t len = dst_len;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        // Keep default value
    }
}

esp_err_t app_config_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS partition issue (%s), erasing...", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_defaults(&s_cfg);

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        read_str(h, "wifi_ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid));
        read_str(h, "wifi_pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass));
        read_str(h, "hostname", s_cfg.hostname, sizeof(s_cfg.hostname));
        read_str(h, "web_pass", s_cfg.web_pass, sizeof(s_cfg.web_pass));

        uint8_t cm = 0;
        if (nvs_get_u8(h, "conn_mode", &cm) == ESP_OK && cm <= CONN_MODE_WSS) {
            s_cfg.conn_mode = cm;
        }
        read_str(h, "wss_url", s_cfg.wss_url, sizeof(s_cfg.wss_url));
        read_str(h, "wss_tok", s_cfg.wss_token, sizeof(s_cfg.wss_token));
        uint8_t winsec = 0;
        if (nvs_get_u8(h, "wss_insec", &winsec) == ESP_OK) {
            s_cfg.wss_insecure = (winsec != 0);
        }
        // Migrate legacy plugin slug /api/plugins/esp-wss-bridge/ws -> /api/plugins/wss-voice-bridge/ws
        char *legacy = strstr(s_cfg.wss_url, "/api/plugins/esp-wss-bridge/ws");
        if (legacy) {
            size_t prefix_len = (size_t)(legacy - s_cfg.wss_url);
            char migrated[sizeof(s_cfg.wss_url)];
            snprintf(migrated, sizeof(migrated), "%.*s/api/plugins/wss-voice-bridge/ws",
                     (int)prefix_len, s_cfg.wss_url);
            strncpy(s_cfg.wss_url, migrated, sizeof(s_cfg.wss_url) - 1);
            s_cfg.wss_url[sizeof(s_cfg.wss_url) - 1] = '\0';
            nvs_handle_t hw;
            if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &hw) == ESP_OK) {
                nvs_set_str(hw, "wss_url", s_cfg.wss_url);
                nvs_commit(hw);
                nvs_close(hw);
            }
            ESP_LOGI(TAG, "Migrated WSS URL -> %s", s_cfg.wss_url);
        }

        read_str(h, "sip_srv", s_cfg.sip_server, sizeof(s_cfg.sip_server));
        uint16_t port = 5060;
        if (nvs_get_u16(h, "sip_port", &port) == ESP_OK && port > 0) {
            s_cfg.sip_port = port;
        }
        read_str(h, "sip_user", s_cfg.sip_user, sizeof(s_cfg.sip_user));
        read_str(h, "sip_pass", s_cfg.sip_pass, sizeof(s_cfg.sip_pass));
        read_str(h, "sip_name", s_cfg.sip_display_name, sizeof(s_cfg.sip_display_name));
        read_str(h, "sip_codec", s_cfg.sip_codec, sizeof(s_cfg.sip_codec));
        read_str(h, "sip_dial", s_cfg.sip_speed_dial, sizeof(s_cfg.sip_speed_dial));

        uint8_t u8 = 0;
        if (nvs_get_u8(h, "sip_auto", &u8) == ESP_OK) {
            s_cfg.sip_auto_answer = (u8 != 0);
        }
        if (nvs_get_u8(h, "spk_vol", &u8) == ESP_OK && u8 <= 100) {
            s_cfg.speaker_volume = u8;
        }
        if (nvs_get_u8(h, "mic_gain", &u8) == ESP_OK && u8 <= 100) {
            s_cfg.mic_gain = u8;
        }
        if (nvs_get_u8(h, "scr_brt", &u8) == ESP_OK && u8 >= 10 && u8 <= 100) {
            s_cfg.screen_brightness = u8;
        }
        uint16_t scr_to = 30;
        if (nvs_get_u16(h, "scr_to", &scr_to) == ESP_OK) {
            s_cfg.screen_timeout_sec = scr_to;
        }
        if (nvs_get_u8(h, "dial_hold", &u8) == ESP_OK && u8 <= 2) {
            s_cfg.dial_hold_sec = u8;
        }
        size_t pb_len = sizeof(s_cfg.phonebook);
        nvs_get_blob(h, "phonebook", s_cfg.phonebook, &pb_len);
        nvs_close(h);
        if (s_cfg.web_pass[0] == '\0') {
            strncpy(s_cfg.web_pass, DEFAULT_WEB_PASS, sizeof(s_cfg.web_pass) - 1);
        }
        ESP_LOGI(TAG, "Loaded config: ssid='%s', sip='%s@%s:%u'",
                 s_cfg.wifi_ssid, s_cfg.sip_user, s_cfg.sip_server, s_cfg.sip_port);
    } else {
        ESP_LOGI(TAG, "No saved config found, using defaults (ssid='%s')", s_cfg.wifi_ssid);
    }

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void app_config_get(app_config_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_mutex);
}

esp_err_t app_config_save(const app_config_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_cfg = *cfg;
    if (s_cfg.hostname[0] == '\0') {
        strncpy(s_cfg.hostname, "aipbx-box", sizeof(s_cfg.hostname) - 1);
    }
    if (s_cfg.web_pass[0] == '\0') {
        strncpy(s_cfg.web_pass, DEFAULT_WEB_PASS, sizeof(s_cfg.web_pass) - 1);
    }
    if (s_cfg.sip_port == 0) {
        s_cfg.sip_port = 5060;
    }
    if (strcmp(s_cfg.sip_codec, "PCMA") != 0 && strcmp(s_cfg.sip_codec, "PCMU") != 0) {
        strncpy(s_cfg.sip_codec, "PCMA", sizeof(s_cfg.sip_codec) - 1);
    }
    if (s_cfg.speaker_volume > 100) s_cfg.speaker_volume = 100;
    if (s_cfg.mic_gain > 100) s_cfg.mic_gain = 100;
    if (s_cfg.screen_brightness < 10) s_cfg.screen_brightness = 10;
    if (s_cfg.screen_brightness > 100) s_cfg.screen_brightness = 100;
    if (s_cfg.conn_mode > CONN_MODE_WSS) s_cfg.conn_mode = CONN_MODE_SIP;
    if (s_cfg.dial_hold_sec > 2) s_cfg.dial_hold_sec = 2;

    nvs_set_str(h, "wifi_ssid", s_cfg.wifi_ssid);
    nvs_set_str(h, "wifi_pass", s_cfg.wifi_pass);
    nvs_set_str(h, "hostname", s_cfg.hostname);
    nvs_set_str(h, "web_pass", s_cfg.web_pass);

    nvs_set_u8(h, "conn_mode", s_cfg.conn_mode);
    nvs_set_str(h, "wss_url", s_cfg.wss_url);
    nvs_set_str(h, "wss_tok", s_cfg.wss_token);
    nvs_set_u8(h, "wss_insec", s_cfg.wss_insecure ? 1 : 0);

    nvs_set_str(h, "sip_srv", s_cfg.sip_server);
    nvs_set_u16(h, "sip_port", s_cfg.sip_port);
    nvs_set_str(h, "sip_user", s_cfg.sip_user);
    nvs_set_str(h, "sip_pass", s_cfg.sip_pass);
    nvs_set_str(h, "sip_name", s_cfg.sip_display_name);
    nvs_set_str(h, "sip_codec", s_cfg.sip_codec);
    nvs_set_str(h, "sip_dial", s_cfg.sip_speed_dial);
    nvs_set_u8(h, "sip_auto", s_cfg.sip_auto_answer ? 1 : 0);

    nvs_set_u8(h, "spk_vol", s_cfg.speaker_volume);
    nvs_set_u8(h, "mic_gain", s_cfg.mic_gain);
    nvs_set_u8(h, "scr_brt", s_cfg.screen_brightness);
    nvs_set_u16(h, "scr_to", s_cfg.screen_timeout_sec);
    nvs_set_u8(h, "dial_hold", s_cfg.dial_hold_sec);
    nvs_set_blob(h, "phonebook", s_cfg.phonebook, sizeof(s_cfg.phonebook));

    err = nvs_commit(h);
    nvs_close(h);
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Saved config (err=%s)", esp_err_to_name(err));
    return err;
}

esp_err_t app_config_factory_reset(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        nvs_erase_all(h);
        err = nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_defaults(&s_cfg);
    xSemaphoreGive(s_mutex);
    ESP_LOGW(TAG, "Factory reset completed");
    return err;
}

bool app_config_has_wifi(const app_config_t *cfg)
{
    return cfg && cfg->wifi_ssid[0] != '\0';
}

bool app_config_has_sip(const app_config_t *cfg)
{
    return cfg && cfg->sip_server[0] != '\0' && cfg->sip_user[0] != '\0';
}

bool app_config_has_wss(const app_config_t *cfg)
{
    return cfg && cfg->wss_url[0] != '\0' && cfg->wss_token[0] != '\0';
}
