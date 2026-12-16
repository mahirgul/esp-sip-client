#include "board_bsp.h"
#include "board_pins.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/rtc_io.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

#define TAG "board_bsp"

static led_strip_handle_t s_led_strip = NULL;
static adc_oneshot_unit_handle_t s_adc_handle = NULL;
static board_btn_cb_t s_btn_cb = NULL;
static i2c_master_bus_handle_t s_tp_i2c_bus = NULL;
static i2c_master_dev_handle_t s_tp_dev = NULL;
static volatile uint16_t s_touch_hold_ms = 1000;
static board_hold_progress_cb_t s_hold_prog_cb = NULL;
static board_drag_cb_t s_drag_cb = NULL;
static volatile int s_last_tap_x = 120;
static volatile int s_last_tap_y = 120;

void board_set_touch_hold_ms(uint16_t ms)
{
    s_touch_hold_ms = ms;
}

void board_set_hold_progress_cb(board_hold_progress_cb_t cb)
{
    s_hold_prog_cb = cb;
}

void board_set_drag_cb(board_drag_cb_t cb)
{
    s_drag_cb = cb;
}

void board_get_last_tap_xy(int *x, int *y)
{
    if (x) *x = s_last_tap_x;
    if (y) *y = s_last_tap_y;
}

static void init_power_latch(void)
{
    rtc_gpio_hold_dis(PIN_POWER_LATCH);
    rtc_gpio_init(PIN_POWER_LATCH);
    rtc_gpio_set_direction(PIN_POWER_LATCH, RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level(PIN_POWER_LATCH, 1);
    ESP_LOGI(TAG, "Power latch enabled on GPIO %d", PIN_POWER_LATCH);
}

static void init_rgb_led(void)
{
    led_strip_config_t strip_cfg = {
        .strip_gpio_num = PIN_RGB_LED,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
        .flags = { .invert_out = false },
    };
    led_strip_rmt_config_t rmt_cfg = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags = { .with_dma = false },
    };
    if (led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &s_led_strip) == ESP_OK) {
        led_strip_clear(s_led_strip);
    } else {
        ESP_LOGW(TAG, "RGB LED init failed");
    }
}

static void init_battery(void)
{
    gpio_config_t chg_cfg = {
        .pin_bit_mask = (1ULL << PIN_BATTERY_CHARGING),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&chg_cfg);

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = ADC_UNIT_1,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    if (adc_oneshot_new_unit(&unit_cfg, &s_adc_handle) == ESP_OK) {
        adc_oneshot_chan_cfg_t chan_cfg = {
            .atten = ADC_ATTEN_DB_12,
            .bitwidth = ADC_BITWIDTH_DEFAULT,
        };
        adc_oneshot_config_channel(s_adc_handle, ADC_CHANNEL_0, &chan_cfg);
    }
}

static void button_task(void *arg)
{
    gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PIN_BOOT_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&btn_cfg);

    bool pressed = false;
    bool long_fired = false;
    int64_t press_start_ms = 0;

    while (1) {
        bool down = (gpio_get_level(PIN_BOOT_BUTTON) == 0);
        int64_t now_ms = esp_timer_get_time() / 1000;

        if (down && !pressed) {
            pressed = true;
            long_fired = false;
            press_start_ms = now_ms;
        } else if (down && pressed && !long_fired) {
            if ((now_ms - press_start_ms) >= 5000) {
                long_fired = true;
                ESP_LOGW(TAG, "BOOT button 5s long press detected");
                if (s_btn_cb) s_btn_cb(BTN_EVENT_LONG_PRESS_5S);
            }
        } else if (!down && pressed) {
            int64_t dur = now_ms - press_start_ms;
            pressed = false;
            if (!long_fired && dur >= 40) {
                ESP_LOGI(TAG, "BOOT button short press (%lld ms)", (long long)dur);
                if (s_btn_cb) s_btn_cb(BTN_EVENT_PHYS_SHORT);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

static void touch_task(void *arg)
{
    bool was_touched = false;
    bool hold_fired = false;
    int drag_axis = 0; // 0=none, 1=horizontal, 2=vertical
    uint8_t last_pct = 0;
    int last_sent_delta = 0;
    int64_t touch_start_ms = 0;
    int64_t ignore_tap_until_ms = 0;
    int start_x = 0, start_y = 0;
    int last_x = 0, last_y = 0;
    const int SWIPE_MIN_PX = 35;
    const int DRAG_START_PX = 14;

    while (1) {
        uint8_t reg = 0x02;
        uint8_t buf[6] = {0};
        if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, buf, sizeof(buf), 50) == ESP_OK) {
            uint8_t num = (buf[0] == 0xFF) ? 0 : (buf[0] & 0x0F);
            int x = ((buf[1] & 0x0F) << 8) | buf[2];
            int y = ((buf[3] & 0x0F) << 8) | buf[4];
            int64_t now_ms = esp_timer_get_time() / 1000;

            if (num > 0) {
                if (!was_touched) {
                    was_touched = true;
                    hold_fired = false;
                    drag_axis = 0;
                    last_pct = 0;
                    last_sent_delta = 0;
                    touch_start_ms = now_ms;
                    start_x = last_x = x;
                    start_y = last_y = y;
                } else {
                    last_x = x;
                    last_y = y;
                    int dx = last_x - start_x;
                    int dy = last_y - start_y;
                    int adx = dx < 0 ? -dx : dx;
                    int ady = dy < 0 ? -dy : dy;

                    // Lock drag axis (horizontal or vertical) once finger moves >= 14 px
                    if (!hold_fired && s_drag_cb && drag_axis == 0 &&
                        (adx >= DRAG_START_PX || ady >= DRAG_START_PX)) {
                        drag_axis = (adx > ady) ? 1 : 2;
                        if (last_pct > 0) {
                            last_pct = 0;
                            if (s_hold_prog_cb) s_hold_prog_cb(0);
                        }
                    }

                    if (drag_axis != 0) {
                        int cur = (drag_axis == 1) ? dx : dy;
                        int d = cur - last_sent_delta;
                        if (d < 0) d = -d;
                        if (d >= 4 || last_sent_delta == 0) {
                            last_sent_delta = cur;
                            s_drag_cb(drag_axis == 1, cur, false);
                        }
                    } else if (!hold_fired && s_touch_hold_ms > 0) {
                        int64_t elapsed = now_ms - touch_start_ms;
                        if (adx < SWIPE_MIN_PX && ady < SWIPE_MIN_PX) {
                            if (elapsed >= (int64_t)s_touch_hold_ms) {
                                hold_fired = true;
                                ignore_tap_until_ms = now_ms + 800;
                                last_pct = 0;
                                if (s_hold_prog_cb) s_hold_prog_cb(0);
                                ESP_LOGI(TAG, "Screen hold detected (%u ms)", (unsigned)s_touch_hold_ms);
                                if (s_btn_cb) s_btn_cb(BTN_EVENT_HOLD);
                            } else if (elapsed >= 80) {
                                uint8_t pct = (uint8_t)((elapsed * 100) / s_touch_hold_ms);
                                if (pct < 1) pct = 1;
                                if (pct > 99) pct = 99;
                                if (pct >= last_pct + 4 || last_pct == 0) {
                                    last_pct = pct;
                                    if (s_hold_prog_cb) s_hold_prog_cb(pct);
                                }
                            }
                        } else if (last_pct > 0) {
                            last_pct = 0;
                            if (s_hold_prog_cb) s_hold_prog_cb(0);
                        }
                    }
                }
            } else if (was_touched) {
                was_touched = false;
                if (last_pct > 0) {
                    last_pct = 0;
                    if (s_hold_prog_cb) s_hold_prog_cb(0);
                }
                if (drag_axis != 0) {
                    int delta = (drag_axis == 1) ? (last_x - start_x) : (last_y - start_y);
                    bool horiz = (drag_axis == 1);
                    drag_axis = 0;
                    if (s_drag_cb) s_drag_cb(horiz, delta, true);
                } else if (!hold_fired && now_ms >= ignore_tap_until_ms) {
                    int64_t dur = now_ms - touch_start_ms;
                    if (dur >= 15 && dur < 600) {
                        s_last_tap_x = last_x;
                        s_last_tap_y = last_y;
                        ESP_LOGI(TAG, "Screen tap (%d,%d, %lld ms)", last_x, last_y, (long long)dur);
                        if (s_btn_cb) s_btn_cb(BTN_EVENT_TAP);
                    }
                }
                hold_fired = false;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

static void init_touch(void)
{
    gpio_config_t rst_cfg = {
        .pin_bit_mask = (1ULL << PIN_TP_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&rst_cfg);

    gpio_config_t int_cfg = {
        .pin_bit_mask = (1ULL << PIN_TP_INT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&int_cfg);

    // Hardware reset pulse for CST816D
    gpio_set_level(PIN_TP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(60));

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_TP_SDA,
        .scl_io_num = PIN_TP_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = { .enable_internal_pullup = true },
    };
    if (i2c_new_master_bus(&bus_cfg, &s_tp_i2c_bus) != ESP_OK) {
        ESP_LOGW(TAG, "Touch I2C bus init failed");
        return;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x15,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(s_tp_i2c_bus, &dev_cfg, &s_tp_dev) != ESP_OK) {
        i2c_del_master_bus(s_tp_i2c_bus);
        s_tp_i2c_bus = NULL;
        return;
    }

    uint8_t reg = 0xA3;
    uint8_t chip_id = 0;
    if (i2c_master_transmit_receive(s_tp_dev, &reg, 1, &chip_id, 1, 100) == ESP_OK) {
        ESP_LOGI(TAG, "CST816D touch controller detected (chip_id=0x%02X)", chip_id);
        xTaskCreate(touch_task, "touch_task", 4096, NULL, 5, NULL);
    } else {
        ESP_LOGW(TAG, "CST816D touch controller not found at 0x15 (non-touch screen)");
        i2c_master_bus_rm_device(s_tp_dev);
        s_tp_dev = NULL;
        i2c_del_master_bus(s_tp_i2c_bus);
        s_tp_i2c_bus = NULL;
    }
}

esp_err_t board_bsp_init(board_btn_cb_t btn_cb)
{
    s_btn_cb = btn_cb;
    init_power_latch();
    init_rgb_led();
    init_battery();
    init_touch();

    xTaskCreate(button_task, "btn_task", 4096, NULL, 5, NULL);
    return ESP_OK;
}

void board_led_set_rgb(uint8_t r, uint8_t g, uint8_t b)
{
    if (!s_led_strip) return;
    led_strip_set_pixel(s_led_strip, 0, r, g, b);
    led_strip_refresh(s_led_strip);
}

void board_read_battery(uint16_t *mv_out, uint8_t *pct_out, bool *charging_out)
{
    int sum = 0;
    int samples = 0;
    if (s_adc_handle) {
        for (int i = 0; i < 4; i++) {
            int raw = 0;
            if (adc_oneshot_read(s_adc_handle, ADC_CHANNEL_0, &raw) == ESP_OK) {
                sum += raw;
                samples++;
            }
        }
    }
    int avg_adc = (samples > 0) ? (sum / samples) : 0;

    // Official Spotpear ESP32-S3-1.28-BOX calibrated Li-Po ADC lookup curve
    static const struct {
        uint16_t adc;
        uint8_t pct;
    } levels[] = {
        {1980,   0},
        {2081,  20},
        {2163,  40},
        {2250,  60},
        {2340,  80},
        {2480, 100},
    };

    uint8_t pct = 0;
    if (avg_adc <= levels[0].adc) {
        pct = 0;
    } else if (avg_adc >= levels[5].adc) {
        pct = 100;
    } else {
        for (int i = 0; i < 5; i++) {
            if (avg_adc >= levels[i].adc && avg_adc < levels[i + 1].adc) {
                pct = (uint8_t)(levels[i].pct +
                    ((avg_adc - levels[i].adc) * (levels[i + 1].pct - levels[i].pct)) /
                    (levels[i + 1].adc - levels[i].adc));
                break;
            }
        }
    }

    // Approximate pack voltage in mV (2480 -> ~4200 mV, 1980 -> ~3350 mV)
    uint32_t mv = (uint32_t)avg_adc * 4200 / 2480;
    bool charging = (gpio_get_level(PIN_BATTERY_CHARGING) == 1) && (pct < 100);

    if (mv_out) *mv_out = (uint16_t)mv;
    if (pct_out) *pct_out = pct;
    if (charging_out) *charging_out = charging;
}
