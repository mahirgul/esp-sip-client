#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BTN_EVENT_PHYS_SHORT = 0, // Physical left (BOOT) button short press
    BTN_EVENT_TAP,            // Screen tap
    BTN_EVENT_HOLD,           // Screen press-and-hold (configurable 1s/2s)
    BTN_EVENT_LONG_PRESS_5S,  // Physical button 5s hold
    BTN_EVENT_SWIPE_UP,
    BTN_EVENT_SWIPE_DOWN,
    BTN_EVENT_SWIPE_LEFT,
    BTN_EVENT_SWIPE_RIGHT,
} board_btn_event_t;

typedef void (*board_btn_cb_t)(board_btn_event_t event);
typedef void (*board_hold_progress_cb_t)(uint8_t pct);
typedef void (*board_drag_cb_t)(bool is_horizontal, int delta, bool finished);

esp_err_t board_bsp_init(board_btn_cb_t btn_cb);
void board_set_touch_hold_ms(uint16_t ms);
void board_set_hold_progress_cb(board_hold_progress_cb_t cb);
void board_set_drag_cb(board_drag_cb_t cb);
void board_get_last_tap_xy(int *x, int *y);
void board_led_set_rgb(uint8_t r, uint8_t g, uint8_t b);
void board_read_battery(uint16_t *mv_out, uint8_t *pct_out, bool *charging_out);

#ifdef __cplusplus
}
#endif
