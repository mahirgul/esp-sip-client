#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Standard G.711 telephony frame: 8000 Hz, 20 ms = 160 samples
#define AUDIO_SAMPLE_RATE       8000
#define AUDIO_FRAME_MS          20
#define AUDIO_FRAME_SAMPLES     (AUDIO_SAMPLE_RATE * AUDIO_FRAME_MS / 1000) // 160

esp_err_t audio_hal_init(uint8_t speaker_vol, uint8_t mic_gain);
void audio_hal_set_volume(uint8_t speaker_vol);
void audio_hal_set_mic_gain(uint8_t mic_gain);
void audio_hal_set_pa_enabled(bool enable);

// Full-duplex 16-bit signed linear PCM @ 8000 Hz mono
int audio_hal_read_pcm(int16_t *samples, size_t count, uint32_t timeout_ms);
int audio_hal_write_pcm(const int16_t *samples, size_t count, uint32_t timeout_ms);

// Non-blocking ringtone control (plays classic phone ring cadence on speaker)
void audio_hal_ring_start(void);
void audio_hal_ring_stop(void);

// G.711 A-law (PCMA, PT 8) and u-law (PCMU, PT 0) helpers
uint8_t g711_linear_to_alaw(int16_t pcm);
int16_t g711_alaw_to_linear(uint8_t alaw);
uint8_t g711_linear_to_ulaw(int16_t pcm);
int16_t g711_ulaw_to_linear(uint8_t ulaw);

#ifdef __cplusplus
}
#endif
