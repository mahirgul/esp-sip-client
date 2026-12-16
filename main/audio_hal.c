#include "audio_hal.h"
#include "board_pins.h"

#include <math.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "audio_hal"

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static i2s_chan_handle_t s_tx_chan = NULL;
static i2s_chan_handle_t s_rx_chan = NULL;
static esp_codec_dev_handle_t s_codec_dev = NULL;
static volatile bool s_ringing = false;
static TaskHandle_t s_ring_task = NULL;

esp_err_t audio_hal_init(uint8_t speaker_vol, uint8_t mic_gain)
{
    // 1. I2C master bus for ES8311 control
    i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_AUDIO_I2C_SDA,
        .scl_io_num = PIN_AUDIO_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = { .enable_internal_pullup = true },
    };
    esp_err_t err = i2c_new_master_bus(&i2c_cfg, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C init failed: %s", esp_err_to_name(err));
        return err;
    }

    // 2. I2S0 full-duplex channel (8000 Hz, 16-bit)
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    chan_cfg.auto_clear = true;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &s_tx_chan, &s_rx_chan));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = AUDIO_SAMPLE_RATE,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false,
        },
        .gpio_cfg = {
            .mclk = PIN_AUDIO_MCLK,
            .bclk = PIN_AUDIO_BCLK,
            .ws   = PIN_AUDIO_WS,
            .dout = PIN_AUDIO_DOUT,
            .din  = PIN_AUDIO_DIN,
            .invert_flags = { .mclk_inv = false, .bclk_inv = false, .ws_inv = false },
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_tx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(s_rx_chan, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(s_tx_chan));
    ESP_ERROR_CHECK(i2s_channel_enable(s_rx_chan));

    // 3. ES8311 via esp_codec_dev
    audio_codec_i2s_cfg_t i2s_data_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = s_rx_chan,
        .tx_handle = s_tx_chan,
    };
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_data_cfg);

    audio_codec_i2c_cfg_t i2c_ctrl_cfg = {
        .port = I2C_NUM_0,
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = s_i2c_bus,
    };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_ctrl_cfg);
    // ES8311 software reset (matches official Spotpear reference init)
    uint8_t reset_val = 0x1F;
    ctrl_if->write_reg(ctrl_if, 0x00, 1, &reset_val, 1);
    vTaskDelay(pdMS_TO_TICKS(5));

    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();

    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = PIN_AUDIO_PA_EN,
        .pa_reverted = false,
        .master_mode = false,
        .use_mclk = true,
        .digital_mic = false,
        .mclk_div = 256,
        .hw_gain = {
            .pa_voltage = 5.0f,
            .codec_dac_voltage = 3.3f,
        },
    };
    const audio_codec_if_t *codec_if = es8311_codec_new(&es_cfg);
    if (!codec_if) {
        ESP_LOGE(TAG, "ES8311 codec creation failed");
        return ESP_FAIL;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_codec_dev = esp_codec_dev_new(&dev_cfg);
    if (!s_codec_dev) {
        ESP_LOGE(TAG, "esp_codec_dev_new failed");
        return ESP_FAIL;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 1,
        .sample_rate = AUDIO_SAMPLE_RATE,
    };
    if (esp_codec_dev_open(s_codec_dev, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "esp_codec_dev_open failed");
        return ESP_FAIL;
    }

    audio_hal_set_mic_gain(mic_gain);

    // Explicitly configure PA enable pin and play a short startup chime at soft volume (<=30%)
    uint8_t chime_vol = (speaker_vol > 30) ? 30 : speaker_vol;
    audio_hal_set_volume(chime_vol);
    gpio_config_t pa_cfg = {
        .pin_bit_mask = (1ULL << PIN_AUDIO_PA_EN),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&pa_cfg);
    audio_hal_set_pa_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(200)); // Wait for NS4150B Class-D amp pop-suppression wake-up

    int16_t chime[AUDIO_FRAME_SAMPLES];
    double ph = 0.0;
    const double step1 = 2.0 * M_PI * 660.0 / AUDIO_SAMPLE_RATE;
    const double step2 = 2.0 * M_PI * 880.0 / AUDIO_SAMPLE_RATE;
    int wr_ok = 0;
    for (int f = 0; f < 20; f++) { // 400 ms two-tone chime
        double st = (f < 10) ? step1 : step2;
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            chime[i] = (int16_t)(sin(ph) * 24000.0);
            ph += st;
        }
        if (audio_hal_write_pcm(chime, AUDIO_FRAME_SAMPLES, 50) > 0) wr_ok++;
    }
    memset(chime, 0, sizeof(chime));
    audio_hal_write_pcm(chime, AUDIO_FRAME_SAMPLES, 50);
    audio_hal_set_pa_enabled(false); // Keep PA muted when idle
    audio_hal_set_volume(speaker_vol); // Restore configured speaker volume
    ESP_LOGI(TAG, "Startup chime played at vol=%u%% (%d/20 frames ok, PA GPIO %d)",
             chime_vol, wr_ok, PIN_AUDIO_PA_EN);

    ESP_LOGI(TAG, "ES8311 full-duplex audio initialized (8kHz 16-bit mono, vol=%u, mic=%u)",
             speaker_vol, mic_gain);
    return ESP_OK;
}

void audio_hal_set_volume(uint8_t speaker_vol)
{
    if (!s_codec_dev) return;
    if (speaker_vol > 100) speaker_vol = 100;
    esp_codec_dev_set_out_vol(s_codec_dev, speaker_vol);
}

void audio_hal_set_mic_gain(uint8_t mic_gain)
{
    if (!s_codec_dev) return;
    if (mic_gain > 100) mic_gain = 100;
    // Map 0..100 -> 0..42 dB ES8311 mic gain
    float db = (float)mic_gain * 0.42f;
    esp_codec_dev_set_in_gain(s_codec_dev, db);
}

void audio_hal_set_pa_enabled(bool enable)
{
    if (s_codec_dev) {
        esp_codec_dev_set_out_mute(s_codec_dev, !enable);
    }
    gpio_set_level(PIN_AUDIO_PA_EN, enable ? 1 : 0);
}

int audio_hal_read_pcm(int16_t *samples, size_t count, uint32_t timeout_ms)
{
    if (!s_codec_dev || !samples || count == 0) return -1;
    int ret = esp_codec_dev_read(s_codec_dev, samples, (int)(count * sizeof(int16_t)));
    return (ret == ESP_CODEC_DEV_OK) ? (int)count : -1;
}

int audio_hal_write_pcm(const int16_t *samples, size_t count, uint32_t timeout_ms)
{
    if (!s_codec_dev || !samples || count == 0) return -1;
    int ret = esp_codec_dev_write(s_codec_dev, (void *)samples, (int)(count * sizeof(int16_t)));
    return (ret == ESP_CODEC_DEV_OK) ? (int)count : -1;
}

static void ring_task(void *arg)
{
    int16_t frame[AUDIO_FRAME_SAMPLES];
    int16_t silence[AUDIO_FRAME_SAMPLES];
    memset(silence, 0, sizeof(silence));

    double phase1 = 0.0, phase2 = 0.0;
    const double step1 = 2.0 * M_PI * 425.0 / AUDIO_SAMPLE_RATE;
    const double step2 = 2.0 * M_PI * 450.0 / AUDIO_SAMPLE_RATE;
    int tick_ms = 0;

    audio_hal_set_pa_enabled(true);
    vTaskDelay(pdMS_TO_TICKS(150)); // Let Class-D PA unmute before ringing

    while (s_ringing) {
        // Cadence: 1000 ms tone, 2000 ms silence
        bool tone_on = (tick_ms % 3000) < 1000;
        if (tone_on) {
            for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
                double s = 0.5 * (sin(phase1) + sin(phase2));
                phase1 += step1;
                phase2 += step2;
                frame[i] = (int16_t)(s * 24000.0);
            }
            audio_hal_write_pcm(frame, AUDIO_FRAME_SAMPLES, 50);
        } else {
            audio_hal_write_pcm(silence, AUDIO_FRAME_SAMPLES, 50);
        }
        tick_ms += AUDIO_FRAME_MS;
    }

    audio_hal_write_pcm(silence, AUDIO_FRAME_SAMPLES, 50);
    s_ring_task = NULL;
    vTaskDelete(NULL);
}

void audio_hal_ring_start(void)
{
    if (s_ringing) return;
    s_ringing = true;
    xTaskCreate(ring_task, "ring_task", 3072, NULL, 5, &s_ring_task);
}

void audio_hal_ring_stop(void)
{
    s_ringing = false;
    int wait = 20;
    while (s_ring_task && wait-- > 0) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// --- ITU-T G.711 A-law (PCMA) & u-law (PCMU) ---

uint8_t g711_linear_to_alaw(int16_t pcm)
{
    int mask;
    int seg;
    if (pcm >= 0) {
        mask = 0xD5;
    } else {
        mask = 0x55;
        pcm = (int16_t)(-pcm - 1);
        if (pcm < 0) pcm = 32767;
    }

    static const int16_t seg_end[8] = {0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF, 0x3FFF, 0x7FFF};
    for (seg = 0; seg < 8; seg++) {
        if (pcm <= seg_end[seg]) break;
    }
    if (seg >= 8) return (uint8_t)(0x7F ^ mask);
    uint8_t aval = (uint8_t)(seg << 4);
    if (seg < 2) aval |= (uint8_t)((pcm >> 4) & 0x0F);
    else aval |= (uint8_t)((pcm >> (seg + 3)) & 0x0F);
    return (uint8_t)(aval ^ mask);
}

int16_t g711_alaw_to_linear(uint8_t alaw)
{
    alaw ^= 0x55;
    int t = (alaw & 0x0F) << 4;
    int seg = (alaw & 0x70) >> 4;
    switch (seg) {
        case 0: t += 8; break;
        case 1: t += 0x108; break;
        default: t += 0x108; t <<= (seg - 1); break;
    }
    return (alaw & 0x80) ? (int16_t)t : (int16_t)(-t);
}

uint8_t g711_linear_to_ulaw(int16_t pcm)
{
    int mask;
    if (pcm < 0) {
        pcm = (int16_t)(-pcm);
        if (pcm < 0) pcm = 32767;
        mask = 0x7F;
    } else {
        mask = 0xFF;
    }
    if (pcm > 32635) pcm = 32635;
    pcm += 0x84;

    int seg = 7;
    for (int exp_mask = 0x4000; (pcm & exp_mask) == 0 && seg > 0; seg--, exp_mask >>= 1) {}
    int mantissa = (pcm >> (seg + 3)) & 0x0F;
    return (uint8_t)(~((seg << 4) | mantissa) & mask);
}

int16_t g711_ulaw_to_linear(uint8_t ulaw)
{
    ulaw = (uint8_t)(~ulaw);
    int t = ((ulaw & 0x0F) << 3) + 0x84;
    t <<= ((ulaw & 0x70) >> 4);
    return (ulaw & 0x80) ? (int16_t)(0x84 - t) : (int16_t)(t - 0x84);
}
