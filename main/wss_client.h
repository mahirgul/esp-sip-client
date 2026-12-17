#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t wss_client_start(void);
void wss_client_stop(void);
void wss_client_dial(const char *number);
void wss_client_answer(void);
void wss_client_hangup(void);
void wss_client_toggle_mute(void);
void wss_client_get_audio_levels(uint8_t *mic_level, uint8_t *spk_level);

#ifdef __cplusplus
}
#endif
