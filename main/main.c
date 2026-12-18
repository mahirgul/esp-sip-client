#include "app_config.h"
#include "app_state.h"
#include "audio_hal.h"
#include "board_bsp.h"
#include "sip_client.h"
#include "wss_client.h"
#include "ui_display.h"
#include "web_portal.h"
#include "wifi_manager.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_log.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define TAG "main"

static app_config_t s_btn_cfg;
static app_state_t s_btn_st;
static SemaphoreHandle_t s_input_lock = NULL;
static volatile int64_t s_last_activity_us = 0;
static uint8_t s_conn_mode = CONN_MODE_SIP;

static esp_err_t voip_start(void)
{
    static app_config_t c;
    app_config_get(&c);
    s_conn_mode = c.conn_mode;
    return (s_conn_mode == CONN_MODE_WSS) ? wss_client_start() : sip_client_start();
}

static void voip_stop(void)
{
    if (s_conn_mode == CONN_MODE_WSS) wss_client_stop();
    else sip_client_stop();
}

static void voip_dial(const char *num)
{
    if (s_conn_mode == CONN_MODE_WSS) wss_client_dial(num);
    else sip_client_dial(num);
}

static void voip_button_action(void)
{
    if (s_conn_mode == CONN_MODE_WSS) {
        static app_state_t st;
        app_state_get(&st);
        if (st.call_state == CALL_STATE_RINGING_IN) {
            wss_client_answer();
        } else if (st.call_state == CALL_STATE_IN_CALL || st.call_state == CALL_STATE_CALLING_OUT) {
            wss_client_hangup();
        } else {
            static app_config_t c;
            app_config_get(&c);
            if (c.sip_speed_dial[0]) wss_client_dial(c.sip_speed_dial);
        }
    } else {
        sip_client_button_action();
    }
}

static void voip_reject_incoming(void)
{
    if (s_conn_mode == CONN_MODE_WSS) wss_client_hangup();
    else sip_client_reject_incoming();
}

static void voip_toggle_mute(void)
{
    if (s_conn_mode == CONN_MODE_WSS) wss_client_toggle_mute();
    else sip_client_toggle_mute();
}

static void voip_get_audio_levels(uint8_t *mic, uint8_t *spk)
{
    if (s_conn_mode == CONN_MODE_WSS) wss_client_get_audio_levels(mic, spk);
    else sip_client_get_audio_levels(mic, spk);
}

static void init_ntp_clock(void)
{
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_setservername(1, "time.google.com");
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP clock sync started");
}

static void wake_screen(void)
{
    s_last_activity_us = esp_timer_get_time();
    app_state_get(&s_btn_st);
    if (s_btn_st.screen_asleep) {
        ui_display_set_brightness(s_btn_st.brightness > 0 ? s_btn_st.brightness : 80);
        app_state_set_screen_asleep(false);
        ESP_LOGI(TAG, "Screen woke up");
    }
}

static void on_state_changed(const app_state_t *st)
{
    if (st->call_state != CALL_STATE_IDLE) {
        s_last_activity_us = esp_timer_get_time();
    }

    if (!st->screen_asleep) {
        ui_display_set_brightness(st->brightness > 0 ? st->brightness : 80);
        ui_display_render(st);
    }
    audio_hal_set_volume(st->volume);
    static app_config_t s_obs_cfg;
    app_config_get(&s_obs_cfg);
    audio_hal_set_mic_gain(s_obs_cfg.mic_gain);
    board_set_touch_hold_ms((uint16_t)s_obs_cfg.dial_hold_sec * 1000);

    if (st->call_state == CALL_STATE_RINGING_IN) {
        board_led_set_rgb(0, 60, 0);
    } else if (st->call_state == CALL_STATE_IN_CALL) {
        if (st->call_muted) board_led_set_rgb(50, 0, 0);
        else board_led_set_rgb(0, 40, 25);
    } else if (st->call_state == CALL_STATE_CALLING_OUT) {
        board_led_set_rgb(0, 30, 50);
    } else if (st->net_state == NET_STATE_AP_SETUP) {
        board_led_set_rgb(40, 22, 0);
    } else if (st->net_state == NET_STATE_STA_CONNECTED) {
        if (st->missed_calls > 0) {
            board_led_set_rgb(45, 10, 0);
        } else if (st->sip_state == SIP_STATE_REGISTERED) {
            board_led_set_rgb(0, st->screen_asleep ? 5 : 35, 0);
        } else if (st->sip_state == SIP_STATE_REG_FAILED) {
            board_led_set_rgb(40, 0, 0);
        } else {
            board_led_set_rgb(0, 15, 40);
        }
    } else {
        board_led_set_rgb(0, 25, 30);
    }
}

static int count_valid_phonebook(void)
{
    app_config_get(&s_btn_cfg);
    int cnt = 0;
    for (int i = 0; i < PHONEBOOK_MAX_ENTRIES; i++) {
        if (s_btn_cfg.phonebook[i].number[0] != '\0') cnt++;
    }
    return cnt;
}

static void adjust_volume(int delta)
{
    app_config_get(&s_btn_cfg);
    int v = (int)s_btn_cfg.speaker_volume + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_btn_cfg.speaker_volume = (uint8_t)v;
    audio_hal_set_volume(s_btn_cfg.speaker_volume);
    app_config_save(&s_btn_cfg);
    app_state_set_settings(s_btn_cfg.speaker_volume, s_btn_cfg.screen_brightness,
                           s_btn_st.settings_sel, s_btn_cfg.sip_auto_answer);
    ESP_LOGI(TAG, "Volume set to %u%%", s_btn_cfg.speaker_volume);
}

static void adjust_brightness(int delta)
{
    app_config_get(&s_btn_cfg);
    int b = (int)s_btn_cfg.screen_brightness + delta;
    if (b < 10) b = 10;
    if (b > 100) b = 100;
    s_btn_cfg.screen_brightness = (uint8_t)b;
    ui_display_set_brightness(s_btn_cfg.screen_brightness);
    app_config_save(&s_btn_cfg);
    app_state_set_settings(s_btn_cfg.speaker_volume, s_btn_cfg.screen_brightness,
                           s_btn_st.settings_sel, s_btn_cfg.sip_auto_answer);
    ESP_LOGI(TAG, "Brightness set to %u%%", s_btn_cfg.screen_brightness);
}

static void toggle_auto_answer(void)
{
    app_config_get(&s_btn_cfg);
    s_btn_cfg.sip_auto_answer = !s_btn_cfg.sip_auto_answer;
    app_config_save(&s_btn_cfg);
    app_state_set_settings(s_btn_cfg.speaker_volume, s_btn_cfg.screen_brightness,
                           s_btn_st.settings_sel, s_btn_cfg.sip_auto_answer);
    ESP_LOGI(TAG, "Auto-answer set to %s", s_btn_cfg.sip_auto_answer ? "ON" : "OFF");
}

static void on_hold_progress_locked(uint8_t pct)
{
    app_state_get(&s_btn_st);
    if (pct == 0) {
        app_state_set_hold_pct(0);
        return;
    }
    if (s_btn_st.screen_asleep || s_btn_st.call_state != CALL_STATE_IDLE ||
        s_btn_st.net_state != NET_STATE_STA_CONNECTED) {
        return;
    }
    bool can_dial = false;
    if (s_btn_st.ui_page == UI_PAGE_RECENTS && s_btn_st.recent_count > 0) {
        can_dial = true;
    } else if (s_btn_st.ui_page == UI_PAGE_PHONEBOOK && count_valid_phonebook() > 0) {
        can_dial = true;
    } else if (s_btn_st.ui_page == UI_PAGE_INFO || s_btn_st.ui_page == UI_PAGE_CLOCK) {
        app_config_get(&s_btn_cfg);
        if (s_btn_cfg.sip_speed_dial[0] != '\0') can_dial = true;
    }
    if (can_dial) {
        s_last_activity_us = esp_timer_get_time();
        app_state_set_hold_pct(pct);
    }
}

static void on_hold_progress(uint8_t pct)
{
    if (!s_input_lock) return;
    xSemaphoreTake(s_input_lock, portMAX_DELAY);
    on_hold_progress_locked(pct);
    xSemaphoreGive(s_input_lock);
}

static void on_drag_locked(bool is_horizontal, int delta, bool finished)
{
    app_state_get(&s_btn_st);
    if (s_btn_st.screen_asleep) return;
    s_last_activity_us = esp_timer_get_time();

    // Active call gestures: Vertical = Volume +/-10%, Horizontal = Toggle Mute
    if (s_btn_st.call_state == CALL_STATE_IN_CALL) {
        if (finished && abs(delta) >= 35) {
            if (!is_horizontal) {
                adjust_volume((delta < 0) ? +10 : -10);
            } else {
                voip_toggle_mute();
            }
        }
        return;
    }

    if (s_btn_st.call_state != CALL_STATE_IDLE || s_btn_st.net_state != NET_STATE_STA_CONNECTED) {
        return;
    }

    if (!is_horizontal) {
        // Live 1:1 vertical menu slide (Clock <-> Info <-> Recents <-> Phonebook <-> Settings)
        if (!finished) {
            ui_display_drag_update(&s_btn_st, delta);
        } else {
            bool commit = (abs(delta) >= 50);
            ui_display_drag_finish(&s_btn_st, delta, commit);
            if (commit) {
                app_state_nav_page((delta < 0) ? +1 : -1);
            }
        }
    } else {
        // Horizontal drag: Settings adjustment OR live 1:1 Recents/Phonebook item slide
        if (s_btn_st.ui_page == UI_PAGE_SETTINGS) {
            if (finished && abs(delta) >= 30) {
                int step = (delta > 0) ? +10 : -10;
                if (s_btn_st.settings_sel == 0) adjust_volume(step);
                else if (s_btn_st.settings_sel == 1) adjust_brightness(step);
                else toggle_auto_answer();
            }
            return;
        }
        if (s_btn_st.ui_page == UI_PAGE_RECENTS || s_btn_st.ui_page == UI_PAGE_PHONEBOOK) {
            int cnt = (s_btn_st.ui_page == UI_PAGE_RECENTS)
                ? s_btn_st.recent_count : count_valid_phonebook();
            if (cnt <= 1) return;
            if (!finished) {
                ui_display_hdrag_update(&s_btn_st, delta, cnt);
            } else {
                bool commit = (abs(delta) >= 45);
                ui_display_hdrag_finish(&s_btn_st, delta, commit, cnt);
                if (commit) {
                    app_state_nav_item((delta < 0) ? +1 : -1, cnt);
                }
            }
        }
    }
}

static void on_drag(bool is_horizontal, int delta, bool finished)
{
    if (!s_input_lock) return;
    xSemaphoreTake(s_input_lock, portMAX_DELAY);
    on_drag_locked(is_horizontal, delta, finished);
    xSemaphoreGive(s_input_lock);
}

static void on_button_event_locked(board_btn_event_t ev)
{
    if (ev == BTN_EVENT_LONG_PRESS_5S) {
        ESP_LOGW(TAG, "Long press -> switching to AP Setup Mode");
        wake_screen();
        voip_stop();
        wifi_manager_enter_ap_setup();
        return;
    }

    app_state_get(&s_btn_st);

    if (s_btn_st.screen_asleep) {
        if (ev == BTN_EVENT_PHYS_SHORT || ev == BTN_EVENT_TAP) {
            wake_screen();
        }
        return;
    }

    s_last_activity_us = esp_timer_get_time();

    if (ev == BTN_EVENT_HOLD) {
        if (s_btn_st.call_state != CALL_STATE_IDLE) return;
        if (s_btn_st.ui_page == UI_PAGE_RECENTS && s_btn_st.recent_count > 0) {
            int idx = s_btn_st.recent_idx;
            if (idx < 0 || idx >= s_btn_st.recent_count) idx = 0;
            voip_dial(s_btn_st.recents[idx].number);
        } else if (s_btn_st.ui_page == UI_PAGE_PHONEBOOK) {
            app_config_get(&s_btn_cfg);
            int valid[PHONEBOOK_MAX_ENTRIES];
            int vcnt = 0;
            for (int i = 0; i < PHONEBOOK_MAX_ENTRIES; i++) {
                if (s_btn_cfg.phonebook[i].number[0] != '\0') valid[vcnt++] = i;
            }
            if (vcnt > 0) {
                int idx = s_btn_st.phonebook_idx;
                if (idx < 0 || idx >= vcnt) idx = 0;
                voip_dial(s_btn_cfg.phonebook[valid[idx]].number);
            }
        } else if (s_btn_st.ui_page == UI_PAGE_INFO || s_btn_st.ui_page == UI_PAGE_CLOCK) {
            voip_button_action();
        }
        return;
    }

    if (ev == BTN_EVENT_TAP || ev == BTN_EVENT_PHYS_SHORT) {
        // Incoming call: left button half = Reject, right half (or physical button) = Answer!
        if (s_btn_st.call_state == CALL_STATE_RINGING_IN) {
            if (ev == BTN_EVENT_TAP) {
                int tx = 120, ty = 120;
                board_get_last_tap_xy(&tx, &ty);
                if (tx < 120 && ty >= 115) {
                    voip_reject_incoming();
                    return;
                }
            }
            voip_button_action();
            return;
        }
        // In call: physical left button toggles Mute, screen tap hangs up!
        if (s_btn_st.call_state == CALL_STATE_IN_CALL) {
            if (ev == BTN_EVENT_PHYS_SHORT) {
                voip_toggle_mute();
            } else {
                voip_button_action();
            }
            return;
        }
        if (s_btn_st.call_state == CALL_STATE_CALLING_OUT) {
            voip_button_action();
            return;
        }

        if (s_btn_st.ui_page == UI_PAGE_DIALPAD) {
            if (ev == BTN_EVENT_PHYS_SHORT) {
                if (s_btn_st.dial_buf[0] != '\0') {
                    char num[24];
                    strncpy(num, s_btn_st.dial_buf, sizeof(num) - 1);
                    num[sizeof(num) - 1] = '\0';
                    app_state_dial_clear();
                    voip_dial(num);
                }
                return;
            }
            int tx = 120, ty = 120;
            board_get_last_tap_xy(&tx, &ty);
            if (ty < 48) {
                app_state_dial_backspace();
                return;
            }
            if (ty >= 204) return;
            int row = (ty < 86) ? 0 : (ty < 124) ? 1 : (ty < 162) ? 2 : 3;
            int col = (tx < 87) ? 0 : (tx < 153) ? 1 : 2;
            static const char PAD[4][3] = {
                {'1', '2', '3'},
                {'4', '5', '6'},
                {'7', '8', '9'},
                {'<', '0', 'C'},
            };
            char k = PAD[row][col];
            if (k == '<') {
                app_state_dial_backspace();
            } else if (k == 'C') {
                if (s_btn_st.dial_buf[0] != '\0') {
                    char num[24];
                    strncpy(num, s_btn_st.dial_buf, sizeof(num) - 1);
                    num[sizeof(num) - 1] = '\0';
                    app_state_dial_clear();
                    voip_dial(num);
                }
            } else {
                app_state_dial_append(k);
            }
            return;
        }

        if (s_btn_st.ui_page == UI_PAGE_SETTINGS) {
            uint8_t next_sel = (uint8_t)((s_btn_st.settings_sel + 1) % 3);
            app_state_set_settings(s_btn_st.volume, s_btn_st.brightness,
                                   next_sel, s_btn_st.auto_answer);
            return;
        }

        app_config_get(&s_btn_cfg);
        if (ev == BTN_EVENT_TAP && s_btn_cfg.dial_hold_sec > 0) {
            return;
        }
        if (s_btn_st.ui_page == UI_PAGE_RECENTS && s_btn_st.recent_count > 0) {
            int idx = s_btn_st.recent_idx;
            if (idx < 0 || idx >= s_btn_st.recent_count) idx = 0;
            voip_dial(s_btn_st.recents[idx].number);
        } else if (s_btn_st.ui_page == UI_PAGE_PHONEBOOK) {
            int valid[PHONEBOOK_MAX_ENTRIES];
            int vcnt = 0;
            for (int i = 0; i < PHONEBOOK_MAX_ENTRIES; i++) {
                if (s_btn_cfg.phonebook[i].number[0] != '\0') valid[vcnt++] = i;
            }
            if (vcnt > 0) {
                int idx = s_btn_st.phonebook_idx;
                if (idx < 0 || idx >= vcnt) idx = 0;
                voip_dial(s_btn_cfg.phonebook[valid[idx]].number);
            }
        } else {
            voip_button_action();
        }
    }
}

static void on_button_event(board_btn_event_t ev)
{
    if (!s_input_lock) return;
    xSemaphoreTake(s_input_lock, portMAX_DELAY);
    on_button_event_locked(ev);
    xSemaphoreGive(s_input_lock);
}

static void ui_anim_task(void *arg)
{
    static app_state_t s_anim_st;
    uint32_t frame = 0;
    int last_min = -1;

    while (1) {
        app_state_get(&s_anim_st);

        if (s_anim_st.call_state != CALL_STATE_IDLE) {
            uint8_t mic = 0, spk = 0;
            voip_get_audio_levels(&mic, &spk);
            ui_display_render_call_anim(&s_anim_st, frame++, mic, spk);

            if (s_anim_st.call_state == CALL_STATE_RINGING_IN) {
                // Pulsing green RGB LED in sync with sonar rings
                uint8_t pulse = (uint8_t)(10 + ((frame * 12) % 55));
                board_led_set_rgb(0, pulse, 0);
            }
            vTaskDelay(pdMS_TO_TICKS(55));
            continue;
        }

        // Idle: refresh Clock page once per minute (or while syncing)
        if (!s_anim_st.screen_asleep &&
            s_anim_st.net_state == NET_STATE_STA_CONNECTED &&
            s_anim_st.ui_page == UI_PAGE_CLOCK &&
            s_anim_st.hold_pct == 0) {
            time_t now = 0;
            struct tm ti = {0};
            time(&now);
            localtime_r(&now, &ti);
            if (ti.tm_min != last_min) {
                last_min = ti.tm_min;
                ui_display_render(&s_anim_st);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static void system_monitor_task(void *arg)
{
    static app_config_t s_mon_cfg;
    static app_state_t s_mon_st;
    int sec_tick = 0;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        sec_tick++;

        if (sec_tick >= 15) {
            sec_tick = 0;
            uint16_t mv = 0;
            uint8_t pct = 0;
            bool chg = false;
            board_read_battery(&mv, &pct, &chg);
            app_state_set_battery(mv, pct, chg);
        }

        app_config_get(&s_mon_cfg);
        if (s_mon_cfg.screen_timeout_sec > 0) {
            app_state_get(&s_mon_st);
            if (!s_mon_st.screen_asleep &&
                s_mon_st.call_state == CALL_STATE_IDLE &&
                s_mon_st.net_state == NET_STATE_STA_CONNECTED) {
                int64_t idle_sec = (esp_timer_get_time() - s_last_activity_us) / 1000000LL;
                if (idle_sec >= (int64_t)s_mon_cfg.screen_timeout_sec) {
                    ESP_LOGI(TAG, "Idle %llds -> turning screen off", (long long)idle_sec);
                    ui_display_set_backlight(false);
                    app_state_set_screen_asleep(true);
                }
            }
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== AiPBX ESP32-S3 Client Booting ===");

    ESP_ERROR_CHECK(app_config_init());
    app_state_init();

    static app_config_t cfg;
    app_config_get(&cfg);

    s_input_lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(board_bsp_init(on_button_event));
    board_set_touch_hold_ms((uint16_t)cfg.dial_hold_sec * 1000);
    board_set_hold_progress_cb(on_hold_progress);
    board_set_drag_cb(on_drag);
    ESP_ERROR_CHECK(ui_display_init());
    ui_display_set_brightness(cfg.screen_brightness);

    if (audio_hal_init(cfg.speaker_volume, cfg.mic_gain) != ESP_OK) {
        ESP_LOGE(TAG, "Audio HAL init failed — continuing without audio");
    }

    s_last_activity_us = esp_timer_get_time();
    app_state_set_observer(on_state_changed);
    app_state_set_settings(cfg.speaker_volume, cfg.screen_brightness, 0, cfg.sip_auto_answer);

    uint16_t mv = 0;
    uint8_t pct = 0;
    bool chg = false;
    board_read_battery(&mv, &pct, &chg);
    app_state_set_battery(mv, pct, chg);

    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(web_portal_start());
    ESP_ERROR_CHECK(wifi_manager_start());
    if (!wifi_manager_is_ap_mode()) {
        init_ntp_clock();
    }
    ESP_ERROR_CHECK(voip_start());

    xTaskCreate(ui_anim_task, "ui_anim", 4096, NULL, 4, NULL);
    xTaskCreate(system_monitor_task, "sys_mon", 3072, NULL, 3, NULL);

    ESP_LOGI(TAG, "AiPBX ESP32-S3 Client ready.");
}
