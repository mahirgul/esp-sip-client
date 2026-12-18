#include "app_state.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define NVS_HIST_NS "aipbx_hist"

static app_state_t s_state;
static app_state_t s_snap;
static SemaphoreHandle_t s_mutex = NULL;
static SemaphoreHandle_t s_notify_mutex = NULL;
static app_state_cb_t s_observer = NULL;

static void notify(void)
{
    if (!s_notify_mutex) return;
    xSemaphoreTake(s_notify_mutex, portMAX_DELAY);
    app_state_cb_t cb;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_snap = s_state;
    cb = s_observer;
    xSemaphoreGive(s_mutex);
    if (cb) {
        cb(&s_snap);
    }
    xSemaphoreGive(s_notify_mutex);
}

static void save_recents_locked(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_HIST_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_i32(h, "cnt", s_state.recent_count);
        nvs_set_blob(h, "list", s_state.recents, sizeof(s_state.recents));
        nvs_commit(h);
        nvs_close(h);
    }
}

void app_state_init(void)
{
    if (!s_mutex) {
        s_mutex = xSemaphoreCreateMutex();
    }
    if (!s_notify_mutex) {
        s_notify_mutex = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(&s_state, 0, sizeof(s_state));
    s_state.net_state = NET_STATE_BOOTING;
    s_state.sip_state = SIP_STATE_UNCONFIGURED;
    s_state.call_state = CALL_STATE_IDLE;
    s_state.ui_page = UI_PAGE_CLOCK;
    s_state.volume = 75;
    s_state.brightness = 80;

    nvs_handle_t h;
    if (nvs_open(NVS_HIST_NS, NVS_READONLY, &h) == ESP_OK) {
        int32_t cnt = 0;
        size_t sz = sizeof(s_state.recents);
        if (nvs_get_i32(h, "cnt", &cnt) == ESP_OK &&
            nvs_get_blob(h, "list", s_state.recents, &sz) == ESP_OK) {
            if (cnt < 0) cnt = 0;
            if (cnt > RECENT_CALLS_MAX) cnt = RECENT_CALLS_MAX;
            s_state.recent_count = (int)cnt;
        }
        nvs_close(h);
    }
    xSemaphoreGive(s_mutex);
}

void app_state_get(app_state_t *out)
{
    if (!out) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_state;
    xSemaphoreGive(s_mutex);
}

void app_state_set_observer(app_state_cb_t cb)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_observer = cb;
    xSemaphoreGive(s_mutex);
}

void app_state_set_net(net_state_t state, const char *ssid, const char *ip, int8_t rssi)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.net_state = state;
    if (ssid) {
        strncpy(s_state.sta_ssid, ssid, sizeof(s_state.sta_ssid) - 1);
        s_state.sta_ssid[sizeof(s_state.sta_ssid) - 1] = '\0';
    }
    if (ip) {
        strncpy(s_state.ip_addr, ip, sizeof(s_state.ip_addr) - 1);
        s_state.ip_addr[sizeof(s_state.ip_addr) - 1] = '\0';
    }
    s_state.wifi_rssi = rssi;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_ap(const char *ap_ssid, const char *ap_ip)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.net_state = NET_STATE_AP_SETUP;
    if (ap_ssid) {
        strncpy(s_state.ap_ssid, ap_ssid, sizeof(s_state.ap_ssid) - 1);
        s_state.ap_ssid[sizeof(s_state.ap_ssid) - 1] = '\0';
    }
    if (ap_ip) {
        strncpy(s_state.ip_addr, ap_ip, sizeof(s_state.ip_addr) - 1);
        s_state.ip_addr[sizeof(s_state.ip_addr) - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_sip(sip_state_t state, const char *ext, const char *detail)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.sip_state = state;
    if (ext) {
        strncpy(s_state.sip_ext, ext, sizeof(s_state.sip_ext) - 1);
        s_state.sip_ext[sizeof(s_state.sip_ext) - 1] = '\0';
    }
    if (detail) {
        strncpy(s_state.sip_detail, detail, sizeof(s_state.sip_detail) - 1);
        s_state.sip_detail[sizeof(s_state.sip_detail) - 1] = '\0';
    }
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_call(call_state_t state, const char *peer_id, uint32_t duration_sec)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.call_state = state;
    if (state != CALL_STATE_IDLE) {
        s_state.screen_asleep = false; // Auto-wake screen atomically without recursive notify
    }
    if (peer_id) {
        strncpy(s_state.peer_id, peer_id, sizeof(s_state.peer_id) - 1);
        s_state.peer_id[sizeof(s_state.peer_id) - 1] = '\0';
    }
    s_state.call_duration_sec = duration_sec;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_battery(uint16_t mv, uint8_t pct, bool charging)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.battery_mv = mv;
    s_state.battery_pct = pct;
    s_state.is_charging = charging;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_add_recent(const char *number, bool is_outgoing)
{
    if (!number || !number[0]) return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    int existing = -1;
    for (int i = 0; i < s_state.recent_count; i++) {
        if (strcmp(s_state.recents[i].number, number) == 0) {
            existing = i;
            break;
        }
    }

    int shift_from = (existing >= 0) ? existing : (s_state.recent_count < RECENT_CALLS_MAX ? s_state.recent_count : RECENT_CALLS_MAX - 1);
    for (int i = shift_from; i > 0; i--) {
        s_state.recents[i] = s_state.recents[i - 1];
    }

    memset(&s_state.recents[0], 0, sizeof(s_state.recents[0]));
    strncpy(s_state.recents[0].number, number, sizeof(s_state.recents[0].number) - 1);
    s_state.recents[0].is_outgoing = is_outgoing;

    if (existing < 0 && s_state.recent_count < RECENT_CALLS_MAX) {
        s_state.recent_count++;
    }
    s_state.recent_idx = 0;
    save_recents_locked();
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_clear_recents(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(s_state.recents, 0, sizeof(s_state.recents));
    s_state.recent_count = 0;
    s_state.recent_idx = 0;
    save_recents_locked();
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_nav_page(int delta)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int p = ((int)s_state.ui_page + delta) % UI_PAGE_COUNT;
    if (p < 0) p += UI_PAGE_COUNT;
    s_state.ui_page = (ui_page_t)p;
    if (s_state.ui_page == UI_PAGE_RECENTS) {
        s_state.missed_calls = 0;
    }
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_nav_item(int delta, int phonebook_valid_count)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.ui_page == UI_PAGE_RECENTS && s_state.recent_count > 0) {
        int idx = (s_state.recent_idx + delta) % s_state.recent_count;
        if (idx < 0) idx += s_state.recent_count;
        s_state.recent_idx = idx;
    } else if (s_state.ui_page == UI_PAGE_PHONEBOOK && phonebook_valid_count > 0) {
        int idx = (s_state.phonebook_idx + delta) % phonebook_valid_count;
        if (idx < 0) idx += phonebook_valid_count;
        s_state.phonebook_idx = idx;
    }
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_settings(uint8_t volume, uint8_t brightness, uint8_t settings_sel, bool auto_answer)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.volume = volume;
    s_state.brightness = brightness;
    s_state.settings_sel = settings_sel;
    s_state.auto_answer = auto_answer;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_set_screen_asleep(bool asleep)
{
    bool changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.screen_asleep != asleep) {
        s_state.screen_asleep = asleep;
        changed = true;
    }
    xSemaphoreGive(s_mutex);
    if (changed) notify();
}

void app_state_set_hold_pct(uint8_t pct)
{
    if (pct > 100) pct = 100;
    bool changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.hold_pct != pct) {
        s_state.hold_pct = pct;
        changed = true;
    }
    xSemaphoreGive(s_mutex);
    if (changed) notify();
}

void app_state_set_muted(bool muted)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.call_muted = muted;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_inc_missed(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.missed_calls < 99) s_state.missed_calls++;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_clear_missed(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_state.missed_calls = 0;
    xSemaphoreGive(s_mutex);
    notify();
}

void app_state_dial_append(char ch)
{
    bool changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t len = strlen(s_state.dial_buf);
    if (len < 18 && len + 1 < sizeof(s_state.dial_buf)) {
        s_state.dial_buf[len] = ch;
        s_state.dial_buf[len + 1] = '\0';
        changed = true;
    }
    xSemaphoreGive(s_mutex);
    if (changed) notify();
}

void app_state_dial_backspace(void)
{
    bool changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t len = strlen(s_state.dial_buf);
    if (len > 0) {
        s_state.dial_buf[len - 1] = '\0';
        changed = true;
    }
    xSemaphoreGive(s_mutex);
    if (changed) notify();
}

void app_state_dial_clear(void)
{
    bool changed = false;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state.dial_buf[0] != '\0') {
        s_state.dial_buf[0] = '\0';
        changed = true;
    }
    xSemaphoreGive(s_mutex);
    if (changed) notify();
}
