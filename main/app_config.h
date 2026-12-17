#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PHONEBOOK_MAX_ENTRIES 10

typedef enum {
    CONN_MODE_SIP = 0, // Local LAN direct SIP/UDP + RTP
    CONN_MODE_WSS = 1, // Cloud WSS (port 443 TLS) via AiPBX Python Bridge
} conn_mode_t;

typedef struct {
    char name[24];
    char number[24];
} phonebook_entry_t;

typedef struct {
    // Wi-Fi settings
    char wifi_ssid[33];
    char wifi_pass[65];
    char hostname[32];

    // Web portal authentication
    char web_pass[65];

    // Connection mode: Local SIP vs Cloud WSS
    uint8_t conn_mode;        // conn_mode_t (0 = SIP, 1 = WSS)
    char wss_url[128];        // e.g. wss://pbx.example.com/ws/esp
    char wss_token[64];       // Device bearer/auth token
    bool wss_insecure;        // Skip TLS CA check (for self-signed certs)

    // SIP / AiPBX subscriber settings
    char sip_server[64];
    uint16_t sip_port;
    char sip_user[32];
    char sip_pass[64];
    char sip_display_name[32];
    char sip_codec[8];        // "PCMA" or "PCMU"
    char sip_speed_dial[32];  // Optional extension dialed on button press when idle
    bool sip_auto_answer;

    // Audio settings
    uint8_t speaker_volume;   // 0..100
    uint8_t mic_gain;         // 0..100

    // Display & interaction settings
    uint8_t screen_brightness;   // 10..100 %
    uint16_t screen_timeout_sec; // 0 = never sleep
    uint8_t dial_hold_sec;       // 0 = tap, 1 = 1s hold, 2 = 2s hold

    // Phonebook (up to 10 contacts)
    phonebook_entry_t phonebook[PHONEBOOK_MAX_ENTRIES];
} app_config_t;

esp_err_t app_config_init(void);
void app_config_get(app_config_t *out);
esp_err_t app_config_save(const app_config_t *cfg);
esp_err_t app_config_factory_reset(void);
bool app_config_has_wifi(const app_config_t *cfg);
bool app_config_has_sip(const app_config_t *cfg);
bool app_config_has_wss(const app_config_t *cfg);

#ifdef __cplusplus
}
#endif
