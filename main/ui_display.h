#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t ui_display_init(void);
void ui_display_set_backlight(bool on);
void ui_display_set_brightness(uint8_t pct); // 0 = OFF, 1..100 = PWM brightness
void ui_display_render(const app_state_t *state);

// Animated call screen renderer (sonar ripples, orbit spinner, live 9-bar EQ)
void ui_display_render_call_anim(const app_state_t *state, uint32_t frame, uint8_t mic_lvl, uint8_t spk_lvl);

// Interactive finger-tracking vertical menu transition
void ui_display_drag_update(const app_state_t *state, int dy);
void ui_display_drag_finish(const app_state_t *state, int dy, bool commit);

// Interactive finger-tracking horizontal item transition (Recents & Phonebook)
void ui_display_hdrag_update(const app_state_t *state, int dx, int item_count);
void ui_display_hdrag_finish(const app_state_t *state, int dx, bool commit, int item_count);

#ifdef __cplusplus
}
#endif
