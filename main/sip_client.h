#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t sip_client_start(void);
void sip_client_stop(void);

// Dial an arbitrary extension (from Recent Calls, Phonebook, or Speed Dial)
esp_err_t sip_client_dial(const char *ext);

// Reject an incoming ringing call (sends 486 Busy Here)
void sip_client_reject_incoming(void);

// Toggle microphone mute during an active call
void sip_client_toggle_mute(void);

// Lock-free live audio levels (0..100) for in-call voice visualizer
void sip_client_get_audio_levels(uint8_t *mic_lvl, uint8_t *spk_lvl);

// Triggered by short button press / tap:
// - If incoming call ringing -> answer
// - If in call or calling out -> hang up
// - If idle & registered & speed_dial configured -> call speed_dial
void sip_client_button_action(void);

#ifdef __cplusplus
}
#endif
