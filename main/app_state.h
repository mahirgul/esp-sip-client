#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RECENT_CALLS_MAX 10

typedef enum {
    NET_STATE_BOOTING = 0,
    NET_STATE_CONNECTING,
    NET_STATE_STA_CONNECTED,
    NET_STATE_AP_SETUP,
} net_state_t;

typedef enum {
    SIP_STATE_UNCONFIGURED = 0,
    SIP_STATE_REGISTERING,
    SIP_STATE_REGISTERED,
    SIP_STATE_REG_FAILED,
} sip_state_t;

typedef enum {
    CALL_STATE_IDLE = 0,
    CALL_STATE_RINGING_IN,
    CALL_STATE_CALLING_OUT,
    CALL_STATE_IN_CALL,
} call_state_t;

typedef enum {
    UI_PAGE_CLOCK = 0,
    UI_PAGE_DIALPAD,
    UI_PAGE_INFO,
    UI_PAGE_RECENTS,
    UI_PAGE_PHONEBOOK,
    UI_PAGE_SETTINGS,
    UI_PAGE_COUNT,
} ui_page_t;

typedef struct {
    char number[32];
    bool is_outgoing;
} recent_call_t;

typedef struct {
    net_state_t net_state;
    char ap_ssid[33];
    char sta_ssid[33];
    char ip_addr[20];
    int8_t wifi_rssi;

    sip_state_t sip_state;
    char sip_ext[32];
    char sip_detail[48];

    call_state_t call_state;
    char peer_id[48];
    uint32_t call_duration_sec;
    bool call_muted;
    uint16_t missed_calls;

    uint16_t battery_mv;
    uint8_t battery_pct;
    bool is_charging;

    // Menu navigation & call history
    ui_page_t ui_page;
    recent_call_t recents[RECENT_CALLS_MAX];
    int recent_count;
    int recent_idx;
    int phonebook_idx;

    // Live audio / display settings
    uint8_t volume;
    uint8_t brightness;
    uint8_t settings_sel; // 0 = Volume, 1 = Brightness, 2 = Auto-Answer
    bool auto_answer;
    bool screen_asleep;
    uint8_t hold_pct;     // 0 = idle, 1..100 = hold-to-dial ring gauge progress
    char dial_buf[24];    // Number being typed on Dialpad page
} app_state_t;

typedef void (*app_state_cb_t)(const app_state_t *state);

void app_state_init(void);
void app_state_get(app_state_t *out);
void app_state_set_observer(app_state_cb_t cb);

void app_state_set_net(net_state_t state, const char *ssid, const char *ip, int8_t rssi);
void app_state_set_ap(const char *ap_ssid, const char *ap_ip);
void app_state_set_sip(sip_state_t state, const char *ext, const char *detail);
void app_state_set_call(call_state_t state, const char *peer_id, uint32_t duration_sec);
void app_state_set_battery(uint16_t mv, uint8_t pct, bool charging);

void app_state_add_recent(const char *number, bool is_outgoing);
void app_state_clear_recents(void);
void app_state_nav_page(int delta);
void app_state_nav_item(int delta, int phonebook_valid_count);
void app_state_set_settings(uint8_t volume, uint8_t brightness, uint8_t settings_sel, bool auto_answer);
void app_state_set_screen_asleep(bool asleep);
void app_state_set_hold_pct(uint8_t pct);
void app_state_set_muted(bool muted);
void app_state_inc_missed(void);
void app_state_clear_missed(void);
void app_state_dial_append(char ch);
void app_state_dial_backspace(void);
void app_state_dial_clear(void);

#ifdef __cplusplus
}
#endif
