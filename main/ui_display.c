#include "ui_display.h"
#include "app_config.h"
#include "board_pins.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_gc9a01.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define TAG "ui_display"

static esp_lcd_panel_handle_t s_panel = NULL;
static uint16_t *s_fb = NULL;
static uint16_t *s_bg_cache = NULL;
static uint16_t *s_page_a = NULL;
static uint16_t *s_page_b = NULL;
static uint16_t *s_dma_strip = NULL;
static uint16_t *s_draw_target = NULL;
static SemaphoreHandle_t s_lock = NULL;
static SemaphoreHandle_t s_tx_done_sem = NULL;
static uint8_t s_last_brightness = 80;

#define DMA_STRIP_LINES 16

static bool IRAM_ATTR lcd_trans_done_cb(esp_lcd_panel_io_handle_t io,
                                        esp_lcd_panel_io_event_data_t *edata,
                                        void *user_ctx)
{
    BaseType_t hpw = pdFALSE;
    if (s_tx_done_sem) {
        xSemaphoreGiveFromISR(s_tx_done_sem, &hpw);
    }
    return hpw == pdTRUE;
}

static void panel_flush_fb(void)
{
    if (!s_panel || !s_fb) return;
    if (!s_dma_strip) {
        esp_lcd_panel_draw_bitmap(s_panel, 0, 0, DISPLAY_WIDTH, DISPLAY_HEIGHT, s_fb);
        if (s_tx_done_sem) xSemaphoreTake(s_tx_done_sem, pdMS_TO_TICKS(200));
        return;
    }
    for (int y = 0; y < DISPLAY_HEIGHT; y += DMA_STRIP_LINES) {
        int h = DISPLAY_HEIGHT - y;
        if (h > DMA_STRIP_LINES) h = DMA_STRIP_LINES;
        memcpy(s_dma_strip, s_fb + y * DISPLAY_WIDTH, (size_t)(DISPLAY_WIDTH * h) * sizeof(uint16_t));
        if (esp_lcd_panel_draw_bitmap(s_panel, 0, y, DISPLAY_WIDTH, y + h, s_dma_strip) == ESP_OK) {
            if (s_tx_done_sem) xSemaphoreTake(s_tx_done_sem, pdMS_TO_TICKS(100));
        }
    }
}

// Drag cache state (protected by s_lock)
static bool s_drag_cached = false;
static bool s_drag_is_horiz = false;
static int s_drag_dir = 0;
static ui_page_t s_drag_page_a = UI_PAGE_CLOCK;
static ui_page_t s_drag_page_b = UI_PAGE_CLOCK;

// --- Fast RGB565 (Big-Endian SPI) Color Math ---

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    uint16_t c = ((uint16_t)(r & 0xF8) << 8) | ((uint16_t)(g & 0xFC) << 3) | (b >> 3);
    return (uint16_t)((c >> 8) | (c << 8)); // Big-endian for SPI LCD
}

static inline void rgb565_unpack(uint16_t be, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint16_t c = (uint16_t)((be >> 8) | (be << 8));
    *r = (uint8_t)((c >> 8) & 0xF8);
    *g = (uint8_t)((c >> 3) & 0xFC);
    *b = (uint8_t)((c << 3) & 0xF8);
}

static inline uint16_t rgb565_lerp(uint16_t c1, uint16_t c2, uint8_t t)
{
    uint8_t r1, g1, b1, r2, g2, b2;
    rgb565_unpack(c1, &r1, &g1, &b1);
    rgb565_unpack(c2, &r2, &g2, &b2);
    uint8_t inv = (uint8_t)(255 - t);
    uint8_t r = (uint8_t)((r1 * inv + r2 * t) >> 8);
    uint8_t g = (uint8_t)((g1 * inv + g2 * t) >> 8);
    uint8_t b = (uint8_t)((b1 * inv + b2 * t) >> 8);
    return rgb565(r, g, b);
}

static inline uint16_t rgb565_scale(uint16_t c, uint16_t mul256)
{
    uint8_t r, g, b;
    rgb565_unpack(c, &r, &g, &b);
    uint32_t nr = ((uint32_t)r * mul256) >> 8;
    uint32_t ng = ((uint32_t)g * mul256) >> 8;
    uint32_t nb = ((uint32_t)b * mul256) >> 8;
    if (nr > 255) nr = 255;
    if (ng > 255) ng = 255;
    if (nb > 255) nb = 255;
    return rgb565((uint8_t)nr, (uint8_t)ng, (uint8_t)nb);
}

static const uint8_t FONT5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // ' ' 32
    {0x00,0x00,0x5F,0x00,0x00}, // '!' 33
    {0x00,0x07,0x00,0x07,0x00}, // '"' 34
    {0x14,0x7F,0x14,0x7F,0x14}, // '#' 35
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$' 36
    {0x23,0x13,0x08,0x64,0x62}, // '%' 37
    {0x36,0x49,0x55,0x22,0x50}, // '&' 38
    {0x00,0x05,0x03,0x00,0x00}, // ''' 39
    {0x00,0x1C,0x22,0x41,0x00}, // '(' 40
    {0x00,0x41,0x22,0x1C,0x00}, // ')' 41
    {0x14,0x08,0x3E,0x08,0x14}, // '*' 42
    {0x08,0x08,0x3E,0x08,0x08}, // '+' 43
    {0x00,0x50,0x30,0x00,0x00}, // ',' 44
    {0x08,0x08,0x08,0x08,0x08}, // '-' 45
    {0x00,0x60,0x60,0x00,0x00}, // '.' 46
    {0x20,0x10,0x08,0x04,0x02}, // '/' 47
    {0x3E,0x51,0x49,0x45,0x3E}, // '0' 48
    {0x00,0x42,0x7F,0x40,0x00}, // '1' 49
    {0x42,0x61,0x51,0x49,0x46}, // '2' 50
    {0x21,0x41,0x45,0x4B,0x31}, // '3' 51
    {0x18,0x14,0x12,0x7F,0x10}, // '4' 52
    {0x27,0x45,0x45,0x45,0x39}, // '5' 53
    {0x3C,0x4A,0x49,0x49,0x30}, // '6' 54
    {0x01,0x71,0x09,0x05,0x03}, // '7' 55
    {0x36,0x49,0x49,0x49,0x36}, // '8' 56
    {0x06,0x49,0x49,0x29,0x1E}, // '9' 57
    {0x00,0x36,0x36,0x00,0x00}, // ':' 58
    {0x00,0x56,0x36,0x00,0x00}, // ';' 59
    {0x08,0x14,0x22,0x41,0x00}, // '<' 60
    {0x14,0x14,0x14,0x14,0x14}, // '=' 61
    {0x00,0x41,0x22,0x14,0x08}, // '>' 62
    {0x02,0x01,0x51,0x09,0x06}, // '?' 63
    {0x32,0x49,0x79,0x41,0x3E}, // '@' 64
    {0x7E,0x11,0x11,0x11,0x7E}, // 'A' 65
    {0x7F,0x49,0x49,0x49,0x36}, // 'B' 66
    {0x3E,0x41,0x41,0x41,0x22}, // 'C' 67
    {0x7F,0x41,0x41,0x22,0x1C}, // 'D' 68
    {0x7F,0x49,0x49,0x49,0x41}, // 'E' 69
    {0x7F,0x09,0x09,0x09,0x01}, // 'F' 70
    {0x3E,0x41,0x49,0x49,0x7A}, // 'G' 71
    {0x7F,0x08,0x08,0x08,0x7F}, // 'H' 72
    {0x00,0x41,0x7F,0x41,0x00}, // 'I' 73
    {0x20,0x40,0x41,0x3F,0x01}, // 'J' 74
    {0x7F,0x08,0x14,0x22,0x41}, // 'K' 75
    {0x7F,0x40,0x40,0x40,0x40}, // 'L' 76
    {0x7F,0x02,0x0C,0x02,0x7F}, // 'M' 77
    {0x7F,0x04,0x08,0x10,0x7F}, // 'N' 78
    {0x3E,0x41,0x41,0x41,0x3E}, // 'O' 79
    {0x7F,0x09,0x09,0x09,0x06}, // 'P' 80
    {0x3E,0x41,0x51,0x21,0x5E}, // 'Q' 81
    {0x7F,0x09,0x19,0x29,0x46}, // 'R' 82
    {0x46,0x49,0x49,0x49,0x31}, // 'S' 83
    {0x01,0x01,0x7F,0x01,0x01}, // 'T' 84
    {0x3F,0x40,0x40,0x40,0x3F}, // 'U' 85
    {0x1F,0x20,0x40,0x20,0x1F}, // 'V' 86
    {0x3F,0x40,0x38,0x40,0x3F}, // 'W' 87
    {0x63,0x14,0x08,0x14,0x63}, // 'X' 88
    {0x07,0x08,0x70,0x08,0x07}, // 'Y' 89
    {0x61,0x51,0x49,0x45,0x43}, // 'Z' 90
    {0x00,0x7F,0x41,0x41,0x00}, // '[' 91
    {0x02,0x04,0x08,0x10,0x20}, // '\' 92
    {0x00,0x41,0x41,0x7F,0x00}, // ']' 93
    {0x04,0x02,0x01,0x02,0x04}, // '^' 94
    {0x40,0x40,0x40,0x40,0x40}, // '_' 95
};

// --- Core Pixel & 3D Primitives ---

static void build_bg_cache(void)
{
    if (!s_bg_cache) return;
    // Deep radial gradient centered slightly above middle + subtle domed glass reflection
    for (int y = 0; y < DISPLAY_HEIGHT; y++) {
        for (int x = 0; x < DISPLAY_WIDTH; x++) {
            int dx = x - 120;
            int dy = y - 120;
            float dist_c = sqrtf((float)(dx * dx + dy * dy));

            // Top-lit radial glow centered at (120, 82)
            int ldx = x - 120;
            int ldy = y - 82;
            float ldist = sqrtf((float)(ldx * ldx + ldy * ldy)) / 150.0f;
            if (ldist > 1.0f) ldist = 1.0f;
            float inv = 1.0f - ldist;
            float glow = inv * inv;

            int r = 7 + (int)(22.0f * glow);
            int g = 11 + (int)(32.0f * glow);
            int b = 20 + (int)(48.0f * glow);

            // Subtle curved watch-glass specular sheen on upper crescent
            if (y < 95 && dist_c < 110.0f) {
                int gx = x - 120;
                int gy = y - 24;
                float gell = ((float)(gx * gx) / (98.0f * 98.0f)) +
                             ((float)(gy * gy) / (58.0f * 58.0f));
                if (gell < 1.0f) {
                    float s = (1.0f - gell) * (1.0f - (float)y / 100.0f);
                    int add = (int)(26.0f * s);
                    r += add;
                    g += add + 2;
                    b += add + 6;
                }
            }

            // Subtle recessed 3D bezel lip just inside the outer ring (r=108..112)
            if (dist_c >= 107.0f && dist_c <= 112.0f) {
                if (y < 120) {
                    r = (r * 6) / 10;
                    g = (g * 6) / 10;
                    b = (b * 6) / 10;
                } else {
                    r += 10;
                    g += 14;
                    b += 20;
                }
            }

            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            s_bg_cache[y * DISPLAY_WIDTH + x] = rgb565((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    }
}

static void fb_fill_bg(void)
{
    uint16_t *dst = s_draw_target ? s_draw_target : s_fb;
    if (s_bg_cache) {
        memcpy(dst, s_bg_cache, DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t));
    } else {
        uint16_t bg = rgb565(12, 16, 28);
        for (int i = 0; i < DISPLAY_WIDTH * DISPLAY_HEIGHT; i++) dst[i] = bg;
    }
}

static inline void fb_pixel(int x, int y, uint16_t color)
{
    if ((unsigned)x < DISPLAY_WIDTH && (unsigned)y < DISPLAY_HEIGHT) {
        uint16_t *dst = s_draw_target ? s_draw_target : s_fb;
        dst[y * DISPLAY_WIDTH + x] = color;
    }
}

static inline void fb_pixel_blend(int x, int y, uint16_t color, uint8_t alpha)
{
    if ((unsigned)x < DISPLAY_WIDTH && (unsigned)y < DISPLAY_HEIGHT) {
        uint16_t *dst = s_draw_target ? s_draw_target : s_fb;
        int idx = y * DISPLAY_WIDTH + x;
        dst[idx] = rgb565_lerp(dst[idx], color, alpha);
    }
}

static void fb_rect(int x, int y, int w, int h, uint16_t color)
{
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            fb_pixel(xx, yy, color);
        }
    }
}

static void fb_rect_blend(int x, int y, int w, int h, uint16_t color, uint8_t alpha)
{
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) {
            fb_pixel_blend(xx, yy, color, alpha);
        }
    }
}

static void fb_dot_3d(int cx, int cy, int r, uint16_t color, bool with_glow)
{
    int r_outer = with_glow ? (r + 3) : r;
    int r2 = r * r;
    int ro2 = r_outer * r_outer;
    uint16_t white = rgb565(255, 255, 255);
    uint16_t dark = rgb565_scale(color, 130);
    for (int y = cy - r_outer; y <= cy + r_outer; y++) {
        int dy = y - cy;
        for (int x = cx - r_outer; x <= cx + r_outer; x++) {
            int dx = x - cx;
            int d2 = dx * dx + dy * dy;
            if (d2 <= r2) {
                // Tiny 3D sphere shading (light from top-left)
                int ldx = dx + r / 3;
                int ldy = dy + r / 3;
                int ld2 = ldx * ldx + ldy * ldy;
                uint16_t col;
                if (ld2 <= (r2 / 4)) {
                    col = rgb565_lerp(color, white, 140);
                } else if (dy > r / 2) {
                    col = dark;
                } else {
                    col = color;
                }
                fb_pixel(x, y, col);
            } else if (with_glow && d2 <= ro2) {
                fb_pixel_blend(x, y, color, 70);
            }
        }
    }
}

// Glossy 3D spherical touch button with drop shadow + glass dome specular + rim light
static void fb_button_3d(int cx, int cy, int r, uint16_t base_col)
{
    uint16_t shadow = rgb565(2, 4, 9);
    uint16_t white = rgb565(255, 255, 255);
    int r2 = r * r;

    // 1. Soft drop shadow shifted (+3, +5)
    int sr = r + 3;
    int sr2 = sr * sr;
    for (int y = cy + 5 - sr; y <= cy + 5 + sr; y++) {
        int dy = y - (cy + 5);
        for (int x = cx + 3 - sr; x <= cx + 3 + sr; x++) {
            int dx = x - (cx + 3);
            int d2 = dx * dx + dy * dy;
            if (d2 <= sr2) {
                uint8_t a = (d2 <= r2) ? 145 : 65;
                fb_pixel_blend(x, y, shadow, a);
            }
        }
    }

    // 2. 3D shaded sphere + upper glass dome gloss + bright top rim
    int inner_rim2 = (r - 2) * (r - 2);
    for (int y = cy - r; y <= cy + r; y++) {
        int dy = y - cy;
        for (int x = cx - r; x <= cx + r; x++) {
            int dx = x - cx;
            int d2 = dx * dx + dy * dy;
            if (d2 > r2) continue;

            // Vertical + radial sphere shading
            float ny = (float)(dy + r) / (float)(2 * r); // 0 top .. 1 bottom
            uint16_t col;
            if (ny < 0.5f) {
                uint8_t t = (uint8_t)((0.5f - ny) * 150.0f);
                col = rgb565_lerp(base_col, white, t);
            } else {
                uint16_t mul = (uint16_t)(256 - (int)((ny - 0.5f) * 210.0f));
                col = rgb565_scale(base_col, mul);
            }

            // Elliptical glass dome specular reflection in upper third
            if (dy < -2) {
                float gx = (float)dx / ((float)r * 0.68f);
                float gy = (float)(dy + (int)(r * 0.44f)) / ((float)r * 0.34f);
                float ge = gx * gx + gy * gy;
                if (ge < 1.0f) {
                    uint8_t shine = (uint8_t)((1.0f - ge) * 140.0f);
                    col = rgb565_lerp(col, white, shine);
                }
            }

            // Crisp 3D rim light (bright top, dark bottom)
            if (d2 >= inner_rim2) {
                col = (dy < 0) ? rgb565_lerp(col, white, 110) : rgb565_scale(col, 155);
            }

            fb_pixel(x, y, col);
        }
    }
}

// 3D Rounded Glass Pill / Card with drop shadow, vertical gradient, top gloss, and bevel rim
static void fb_pill_3d(int x, int y, int w, int h, int rad, uint16_t base_col,
                       uint16_t border_col, bool raised_glow)
{
    if (rad > h / 2) rad = h / 2;
    if (rad > w / 2) rad = w / 2;
    int r2 = rad * rad;
    uint16_t shadow = rgb565(2, 4, 9);
    uint16_t white = rgb565(255, 255, 255);

    // 1. Soft drop shadow (+2, +3)
    for (int yy = 0; yy < h; yy++) {
        for (int xx = 0; xx < w; xx++) {
            int cx = (xx < rad) ? rad : (xx >= w - rad ? w - rad - 1 : xx);
            int cy = (yy < rad) ? rad : (yy >= h - rad ? h - rad - 1 : yy);
            int dx = xx - cx;
            int dy = yy - cy;
            if (dx * dx + dy * dy <= r2) {
                fb_pixel_blend(x + xx + 2, y + yy + 3, shadow, 130);
            }
        }
    }

    // 2. Pill body with vertical gradient + glass upper sheen + 1px bevel border
    for (int yy = 0; yy < h; yy++) {
        uint16_t row_col;
        if (yy < h / 2) {
            uint8_t t = (uint8_t)(((h / 2 - yy) * 75) / (h / 2 + 1));
            row_col = rgb565_lerp(base_col, white, t);
        } else {
            uint16_t mul = (uint16_t)(256 - ((yy - h / 2) * 85) / (h / 2 + 1));
            row_col = rgb565_scale(base_col, mul);
        }

        for (int xx = 0; xx < w; xx++) {
            int cx = (xx < rad) ? rad : (xx >= w - rad ? w - rad - 1 : xx);
            int cy = (yy < rad) ? rad : (yy >= h - rad ? h - rad - 1 : yy);
            int dx = xx - cx;
            int dy = yy - cy;
            int d2 = dx * dx + dy * dy;
            if (d2 > r2) continue;

            bool is_edge = (xx == 0 || xx == w - 1 || yy == 0 || yy == h - 1 ||
                            (d2 >= (rad - 1) * (rad - 1) && (xx < rad || xx >= w - rad) &&
                             (yy < rad || yy >= h - rad)));

            if (is_edge) {
                uint16_t bc = (yy < h / 2) ? rgb565_lerp(border_col, white, raised_glow ? 120 : 55)
                                           : rgb565_scale(border_col, 150);
                fb_pixel(x + xx, y + yy, bc);
            } else {
                fb_pixel(x + xx, y + yy, row_col);
            }
        }
    }
}

// 3D Illuminated Tube Ring with inner glow halo + specular center band
static void fb_ring_3d(int cx, int cy, int r_inner, int r_outer, uint16_t color)
{
    int r_glow = r_inner - 4;
    if (r_glow < 0) r_glow = 0;
    int r_glow2 = r_glow * r_glow;
    int r_in2 = r_inner * r_inner;
    int r_out2 = r_outer * r_outer;
    int r_mid = (r_inner + r_outer) / 2;
    int r_mid_lo2 = (r_mid - 1) * (r_mid - 1);
    int r_mid_hi2 = (r_mid + 1) * (r_mid + 1);

    uint16_t white = rgb565(255, 255, 255);
    uint16_t col_hi = rgb565_lerp(color, white, 95);
    uint16_t col_lo = rgb565_scale(color, 170);

    for (int y = cy - r_outer; y <= cy + r_outer; y++) {
        int dy = y - cy;
        int dy2 = dy * dy;
        for (int x = cx - r_outer; x <= cx + r_outer; x++) {
            int dx = x - cx;
            int d2 = dx * dx + dy2;
            if (d2 >= r_in2 && d2 <= r_out2) {
                uint16_t c;
                if (d2 >= r_mid_lo2 && d2 <= r_mid_hi2) {
                    c = (dy < 0) ? col_hi : rgb565_lerp(color, white, 45);
                } else {
                    c = col_lo;
                }
                fb_pixel(x, y, c);
            } else if (d2 >= r_glow2 && d2 < r_in2) {
                fb_pixel_blend(x, y, color, 48);
            }
        }
    }
}

// 3D Illuminated Arc (Hold-to-Dial gauge, Battery ring, Calling orbit)
static void fb_arc_deg_3d(int cx, int cy, int r_inner, int r_outer, float start_deg, float sweep_deg,
                          uint16_t fill_col, uint16_t track_col, bool draw_track)
{
    float s_rad = start_deg * (float)M_PI / 180.0f;
    float w_rad = sweep_deg * (float)M_PI / 180.0f;
    int r_glow = r_inner - 4;
    if (r_glow < 0) r_glow = 0;
    int r_glow2 = r_glow * r_glow;
    int r_in2 = r_inner * r_inner;
    int r_out2 = r_outer * r_outer;
    int r_mid = (r_inner + r_outer) / 2;
    int r_mid_lo2 = (r_mid - 2) * (r_mid - 2);
    int r_mid_hi2 = (r_mid + 2) * (r_mid + 2);

    uint16_t white = rgb565(255, 255, 255);
    uint16_t fill_hi = rgb565_lerp(fill_col, white, 105);
    uint16_t fill_lo = rgb565_scale(fill_col, 175);
    uint16_t track_lo = rgb565_scale(track_col, 180);

    for (int y = cy - r_outer; y <= cy + r_outer; y++) {
        int dy = y - cy;
        int dy2 = dy * dy;
        for (int x = cx - r_outer; x <= cx + r_outer; x++) {
            int dx = x - cx;
            int d2 = dx * dx + dy2;
            if (d2 < r_glow2 || d2 > r_out2) continue;

            float ang = atan2f((float)dx, (float)(-dy));
            if (ang < 0.0f) ang += 2.0f * (float)M_PI;
            float rel = ang - s_rad;
            while (rel < 0.0f) rel += 2.0f * (float)M_PI;
            while (rel >= 2.0f * (float)M_PI) rel -= 2.0f * (float)M_PI;

            bool in_arc = (rel <= w_rad);
            if (d2 >= r_in2) {
                if (in_arc) {
                    uint16_t c = (d2 >= r_mid_lo2 && d2 <= r_mid_hi2) ? fill_hi : fill_lo;
                    fb_pixel(x, y, c);
                } else if (draw_track) {
                    uint16_t c = (d2 >= r_mid_lo2 && d2 <= r_mid_hi2) ? track_col : track_lo;
                    fb_pixel(x, y, c);
                }
            } else if (in_arc) {
                fb_pixel_blend(x, y, fill_col, 55);
            }
        }
    }
}

static void fb_page_dots(ui_page_t active, uint16_t active_col, uint16_t dim_col)
{
    int xs[6] = {80, 96, 112, 128, 144, 160};
    for (int i = 0; i < UI_PAGE_COUNT && i < 6; i++) {
        bool is_act = (i == (int)active);
        fb_dot_3d(xs[i], 214, is_act ? 4 : 3, is_act ? active_col : dim_col, is_act);
    }
}

// 3D Cylindrical Glossy Progress Bar
static void fb_bar_3d(int x, int y, int w, int h, uint8_t pct, uint16_t fill_col, uint16_t track_col)
{
    if (pct > 100) pct = 100;
    uint16_t white = rgb565(255, 255, 255);
    uint16_t shadow = rgb565(3, 5, 11);

    // Recessed track with top inner shadow & subtle bottom catch-light
    for (int yy = 0; yy < h; yy++) {
        uint16_t tc = (yy == 0) ? shadow
                    : (yy == h - 1) ? rgb565_lerp(track_col, white, 35)
                    : track_col;
        for (int xx = 0; xx < w; xx++) {
            fb_pixel(x + xx, y + yy, tc);
        }
    }

    int fw = (w * pct) / 100;
    if (fw > 0) {
        for (int yy = 0; yy < h; yy++) {
            uint16_t fc;
            if (yy <= h / 3) {
                fc = rgb565_lerp(fill_col, white, 115); // Glossy upper highlight
            } else if (yy >= (h * 2) / 3) {
                fc = rgb565_scale(fill_col, 165);       // Cylindrical lower shade
            } else {
                fc = fill_col;
            }
            for (int xx = 0; xx < fw; xx++) {
                fb_pixel(x + xx, y + yy, fc);
            }
        }
        // Luminous tip highlight
        if (fw >= 2) {
            fb_rect(x + fw - 2, y + 1, 2, (h > 2) ? (h - 2) : h, rgb565_lerp(fill_col, white, 180));
        }
    }
}

// 3D Embossed Character: soft drop shadow + vertical metallic/glossy gradient
static void fb_char_3d(int x, int y, char c, int scale, uint16_t color, bool with_shadow)
{
    int uc = toupper((unsigned char)c);
    if (uc < 32 || uc > 95) uc = '?';
    const uint8_t *glyph = FONT5X7[uc - 32];
    uint16_t white = rgb565(255, 255, 255);
    uint16_t shadow_col = rgb565(2, 4, 10);

    // 1. Soft 3D drop shadow
    if (with_shadow) {
        int sx = (scale >= 4) ? 3 : ((scale >= 2) ? 2 : 1);
        int sy = (scale >= 4) ? 4 : ((scale >= 2) ? 2 : 1);
        uint8_t sa = (scale >= 3) ? 175 : 145;
        for (int col = 0; col < 5; col++) {
            uint8_t bits = glyph[col];
            for (int row = 0; row < 7; row++) {
                if (bits & (1 << row)) {
                    fb_rect_blend(x + col * scale + sx, y + row * scale + sy,
                                  scale, scale, shadow_col, sa);
                }
            }
        }
    }

    // 2. Vertical 3D gradient foreground (top bright specular -> mid vivid -> bottom shaded)
    for (int row = 0; row < 7; row++) {
        uint16_t rcol;
        if (row <= 1) {
            rcol = rgb565_lerp(color, white, (row == 0) ? 120 : 65);
        } else if (row >= 5) {
            rcol = rgb565_scale(color, (row == 6) ? 165 : 205);
        } else {
            rcol = color;
        }
        for (int col = 0; col < 5; col++) {
            if (glyph[col] & (1 << row)) {
                fb_rect(x + col * scale, y + row * scale, scale, scale, rcol);
            }
        }
    }
}

static void fb_text_centered(int y, const char *str, int scale, uint16_t color)
{
    if (!str || !str[0]) return;
    int len = (int)strlen(str);
    int char_w = 6 * scale;
    int max_chars = (DISPLAY_WIDTH - 20) / char_w;
    if (len > max_chars) len = max_chars;
    int total_w = len * char_w - scale;
    int x = (DISPLAY_WIDTH - total_w) / 2;
    for (int i = 0; i < len; i++) {
        fb_char_3d(x + i * char_w, y, str[i], scale, color, true);
    }
}

static void fb_text_at(int x, int y, const char *str, int scale, uint16_t color)
{
    int char_w = 6 * scale;
    for (int i = 0; str[i]; i++) {
        fb_char_3d(x + i * char_w, y, str[i], scale, color, true);
    }
}

// --- Display Hardware Init ---

esp_err_t ui_display_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_tx_done_sem = xSemaphoreCreateBinary();
    size_t fb_bytes = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
    s_fb = heap_caps_malloc(fb_bytes, MALLOC_CAP_SPIRAM);
    if (!s_fb) s_fb = heap_caps_malloc(fb_bytes, MALLOC_CAP_DEFAULT);
    s_bg_cache = heap_caps_malloc(fb_bytes, MALLOC_CAP_SPIRAM);
    s_page_a = heap_caps_malloc(fb_bytes, MALLOC_CAP_SPIRAM);
    s_page_b = heap_caps_malloc(fb_bytes, MALLOC_CAP_SPIRAM);
    s_dma_strip = heap_caps_malloc(DISPLAY_WIDTH * DMA_STRIP_LINES * sizeof(uint16_t),
                                   MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    s_draw_target = s_fb;
    if (!s_fb) {
        ESP_LOGE(TAG, "Failed to allocate framebuffer");
        return ESP_ERR_NO_MEM;
    }

    build_bg_cache();

    ledc_timer_config_t ledc_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));

    ledc_channel_config_t ledc_ch = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .timer_sel = LEDC_TIMER_0,
        .duty = LCD_BL_INVERTED ? 1023 : 0,
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ledc_ch));

    spi_bus_config_t buscfg = GC9A01_PANEL_BUS_SPI_CONFIG(
        PIN_LCD_SCLK, PIN_LCD_MOSI, DISPLAY_WIDTH * DMA_STRIP_LINES * sizeof(uint16_t));
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_cfg = GC9A01_PANEL_IO_SPI_CONFIG(
        PIN_LCD_CS, PIN_LCD_DC, lcd_trans_done_cb, NULL);
    io_cfg.pclk_hz = LCD_SPI_HZ;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)SPI2_HOST, &io_cfg, &io_handle));

    esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_gc9a01(io_handle, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(s_panel, true, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    fb_fill_bg();
    panel_flush_fb();
    ui_display_set_backlight(true);

    ESP_LOGI(TAG, "GC9A01 240x240 round display initialized (3D glossy renderer)");
    return ESP_OK;
}

void ui_display_set_brightness(uint8_t pct)
{
    if (pct > 100) pct = 100;
    if (pct > 0) s_last_brightness = pct;
    uint32_t raw = (uint32_t)pct * 1023 / 100;
    uint32_t duty = LCD_BL_INVERTED ? (1023 - raw) : raw;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void ui_display_set_backlight(bool on)
{
    ui_display_set_brightness(on ? s_last_brightness : 0);
}

static uint16_t get_page_ring_color(const app_state_t *st, ui_page_t page)
{
    uint16_t cyan = rgb565(40, 205, 245);
    uint16_t green = rgb565(34, 210, 102);
    uint16_t amber = rgb565(245, 165, 20);
    uint16_t red = rgb565(239, 68, 68);
    uint16_t blue = rgb565(59, 130, 246);
    uint16_t purple = rgb565(175, 95, 250);

    if (page == UI_PAGE_DIALPAD) return blue;
    if (page == UI_PAGE_RECENTS) return amber;
    if (page == UI_PAGE_PHONEBOOK) return purple;
    if (page == UI_PAGE_SETTINGS) return cyan;
    if (st->sip_state == SIP_STATE_REGISTERED) return green;
    if (st->sip_state == SIP_STATE_REG_FAILED) return red;
    return blue;
}

static void render_idle_page_content(uint16_t *dst, const app_state_t *st, ui_page_t page,
                                     bool with_ring, int override_idx)
{
    s_draw_target = dst;
    uint16_t white = rgb565(242, 246, 255);
    uint16_t muted = rgb565(145, 162, 190);
    uint16_t cyan = rgb565(40, 205, 245);
    uint16_t green = rgb565(34, 210, 102);
    uint16_t amber = rgb565(245, 165, 20);
    uint16_t red = rgb565(239, 68, 68);
    uint16_t blue = rgb565(59, 130, 246);
    uint16_t purple = rgb565(175, 95, 250);
    uint16_t dim = rgb565(60, 76, 106);
    uint16_t card_bg = rgb565(22, 32, 54);
    uint16_t card_bdr = rgb565(58, 80, 120);

    fb_fill_bg();

    if (with_ring) {
        if (st->hold_pct > 0) {
            fb_arc_deg_3d(120, 120, 103, 119, 0.0f, (float)st->hold_pct * 3.6f,
                          rgb565(34, 235, 115), rgb565(20, 44, 34), true);
        } else if (page == UI_PAGE_CLOCK) {
            uint16_t bat_col = (st->battery_pct > 30) ? green : (st->battery_pct > 15 ? amber : red);
            fb_arc_deg_3d(120, 120, 113, 119, 0.0f, (float)st->battery_pct * 3.6f,
                          bat_col, rgb565(26, 36, 56), true);
        } else {
            fb_ring_3d(120, 120, 112, 119, get_page_ring_color(st, page));
        }
    }

    if (page == UI_PAGE_CLOCK) {
        // Top SIP status pill with glowing 3D indicator dot + extension
        fb_pill_3d(58, 34, 124, 24, 12, card_bg, card_bdr, false);
        uint16_t dot_col = (st->sip_state == SIP_STATE_REGISTERED) ? green :
                           (st->sip_state == SIP_STATE_REG_FAILED) ? red : amber;
        fb_dot_3d(73, 46, 5, dot_col, true);
        fb_text_at(85, 39, st->sip_ext[0] ? st->sip_ext : "AIPBX", 2, white);

        // Big 3D Embossed NTP Digital Clock
        time_t now = 0;
        struct tm ti = {0};
        time(&now);
        localtime_r(&now, &ti);

        char tbuf[16];
        char dbuf[24];
        if (ti.tm_year >= (2024 - 1900)) {
            static const char *DAYS[7] = {"SUN","MON","TUE","WED","THU","FRI","SAT"};
            static const char *MONS[12] = {"JAN","FEB","MAR","APR","MAY","JUN","JUL","AUG","SEP","OCT","NOV","DEC"};
            snprintf(tbuf, sizeof(tbuf), "%02d:%02d", ti.tm_hour, ti.tm_min);
            snprintf(dbuf, sizeof(dbuf), "%s %02d %s",
                     DAYS[ti.tm_wday % 7], ti.tm_mday, MONS[ti.tm_mon % 12]);
        } else {
            snprintf(tbuf, sizeof(tbuf), "--:--");
            snprintf(dbuf, sizeof(dbuf), "SYNCING TIME");
        }

        fb_text_centered(76, tbuf, 5, white);
        fb_text_centered(130, dbuf, 2, cyan);

        if (st->missed_calls > 0) {
            fb_pill_3d(48, 160, 144, 26, 13, rgb565(170, 26, 36), red, true);
            char mbuf[20];
            snprintf(mbuf, sizeof(mbuf), "%u MISSED", (unsigned)st->missed_calls);
            fb_text_centered(166, mbuf, 2, white);
        } else {
            fb_pill_3d(56, 162, 128, 24, 12, card_bg, card_bdr, false);
            char bat[20];
            snprintf(bat, sizeof(bat), "BAT %u%%%s", st->battery_pct, st->is_charging ? "+" : "");
            fb_text_centered(167, bat, 2, st->is_charging ? green : muted);
        }
        fb_page_dots(UI_PAGE_CLOCK, green, dim);
    } else if (page == UI_PAGE_DIALPAD) {
        // Top number display pill (compact at top to maximize keypad area)
        fb_pill_3d(54, 22, 132, 24, 11, card_bg, st->dial_buf[0] ? cyan : card_bdr, st->dial_buf[0] != '\0');
        if (st->dial_buf[0]) {
            size_t dlen = strlen(st->dial_buf);
            const char *disp = (dlen > 10) ? (st->dial_buf + dlen - 10) : st->dial_buf;
            fb_text_centered(27, disp, 2, white);
        } else {
            fb_text_centered(27, "DIAL...", 2, muted);
        }

        // 4x3 Large Edge-Hugging 3D Glossy Keypad Grid
        static const char *KEYS[4][3] = {
            {"1", "2", "3"},
            {"4", "5", "6"},
            {"7", "8", "9"},
            {"<", "0", "OK"},
        };
        static const int ROW_Y[4] = {50, 88, 126, 164};
        static const int ROW_W[4] = {58, 64, 64, 56};
        static const int ROW_X[4][3] = {
            {28, 91, 154},
            {18, 88, 158},
            {18, 88, 158},
            {32, 92, 152},
        };
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 3; c++) {
                int kx = ROW_X[r][c];
                int ky = ROW_Y[r];
                int kw = ROW_W[r];
                int kh = 34;
                uint16_t kbg = card_bg;
                uint16_t kbdr = card_bdr;
                uint16_t ktxt = white;
                bool glow = false;

                if (r == 3 && c == 0) {
                    // Backspace key (Amber)
                    kbg = rgb565(68, 44, 16);
                    kbdr = amber;
                    ktxt = amber;
                } else if (r == 3 && c == 2) {
                    // Call key (Bright 3D Green when number entered)
                    bool ready = (st->dial_buf[0] != '\0');
                    kbg = ready ? rgb565(20, 125, 62) : rgb565(18, 48, 34);
                    kbdr = ready ? green : rgb565(34, 88, 56);
                    ktxt = ready ? white : muted;
                    glow = ready;
                }

                fb_pill_3d(kx, ky, kw, kh, 11, kbg, kbdr, glow);
                const char *lbl = KEYS[r][c];
                int sc = (strlen(lbl) == 1) ? 3 : 2;
                int tw = (int)strlen(lbl) * (6 * sc) - sc;
                int th = 7 * sc;
                fb_text_at(kx + (kw - tw) / 2, ky + (kh - th) / 2, lbl, sc, ktxt);
            }
        }
        fb_page_dots(UI_PAGE_DIALPAD, blue, dim);
    } else if (page == UI_PAGE_RECENTS) {
        fb_text_centered(32, "RECENTS", 2, amber);
        if (st->recent_count <= 0) {
            fb_pill_3d(38, 94, 164, 40, 14, card_bg, card_bdr, false);
            fb_text_centered(107, "NO CALLS YET", 2, muted);
        } else {
            int idx = (override_idx >= 0) ? override_idx : st->recent_idx;
            if (idx < 0 || idx >= st->recent_count) idx = 0;
            const recent_call_t *rc = &st->recents[idx];

            // 3D Contact Card
            fb_pill_3d(26, 58, 188, 82, 16, card_bg, amber, true);
            fb_text_centered(67, rc->is_outgoing ? "OUTGOING" : "INCOMING", 2,
                             rc->is_outgoing ? cyan : green);
            int sc = (strlen(rc->number) > 9) ? 2 : 3;
            fb_text_centered(100, rc->number, sc, white);

            char nav[24];
            snprintf(nav, sizeof(nav), "<  %d / %d  >", idx + 1, st->recent_count);
            fb_text_centered(149, nav, 2, muted);

            static app_config_t s_rc_cfg;
            app_config_get(&s_rc_cfg);
            const char *hint = (s_rc_cfg.dial_hold_sec == 0) ? "TAP TO CALL" :
                               (s_rc_cfg.dial_hold_sec == 2) ? "HOLD 2S CALL" : "HOLD 1S CALL";
            fb_pill_3d(44, 174, 152, 24, 12, rgb565(18, 82, 46), green, true);
            fb_text_centered(179, hint, 2, white);
        }
        fb_page_dots(UI_PAGE_RECENTS, amber, dim);
    } else if (page == UI_PAGE_PHONEBOOK) {
        fb_text_centered(32, "PHONEBOOK", 2, purple);
        static app_config_t s_ui_cfg;
        app_config_get(&s_ui_cfg);
        int valid[PHONEBOOK_MAX_ENTRIES];
        int vcnt = 0;
        for (int i = 0; i < PHONEBOOK_MAX_ENTRIES; i++) {
            if (s_ui_cfg.phonebook[i].number[0] != '\0') valid[vcnt++] = i;
        }
        if (vcnt == 0) {
            fb_pill_3d(34, 86, 172, 62, 16, card_bg, card_bdr, false);
            fb_text_centered(97, "EMPTY", 2, muted);
            fb_text_centered(124, "ADD IN WEB UI", 2, cyan);
        } else {
            int idx = (override_idx >= 0) ? override_idx : st->phonebook_idx;
            if (idx < 0 || idx >= vcnt) idx = 0;
            const phonebook_entry_t *e = &s_ui_cfg.phonebook[valid[idx]];
            const char *nm = e->name[0] ? e->name : "CONTACT";

            fb_pill_3d(26, 58, 188, 82, 16, card_bg, purple, true);
            fb_text_centered(67, nm, 2, white);
            int sc = (strlen(e->number) > 9) ? 2 : 3;
            fb_text_centered(100, e->number, sc, cyan);

            char nav[24];
            snprintf(nav, sizeof(nav), "<  %d / %d  >", idx + 1, vcnt);
            fb_text_centered(149, nav, 2, muted);

            const char *hint = (s_ui_cfg.dial_hold_sec == 0) ? "TAP TO CALL" :
                               (s_ui_cfg.dial_hold_sec == 2) ? "HOLD 2S CALL" : "HOLD 1S CALL";
            fb_pill_3d(44, 174, 152, 24, 12, rgb565(18, 82, 46), green, true);
            fb_text_centered(179, hint, 2, white);
        }
        fb_page_dots(UI_PAGE_PHONEBOOK, purple, dim);
    } else if (page == UI_PAGE_SETTINGS) {
        fb_text_centered(24, "SETTINGS", 2, cyan);

        char vline[24], bline[24], aline[24];
        snprintf(vline, sizeof(vline), "%sVOL  %u%%", (st->settings_sel == 0) ? "> " : "  ", st->volume);
        snprintf(bline, sizeof(bline), "%sBRT  %u%%", (st->settings_sel == 1) ? "> " : "  ", st->brightness);
        snprintf(aline, sizeof(aline), "%sAUTO %s", (st->settings_sel == 2) ? "> " : "  ",
                 st->auto_answer ? "ON" : "OFF");

        // Row 0: Volume
        if (st->settings_sel == 0) fb_pill_3d(34, 46, 172, 38, 10, rgb565(36, 30, 22), amber, true);
        fb_text_centered(51, vline, 2, (st->settings_sel == 0) ? amber : muted);
        fb_bar_3d(48, 70, 144, 9, st->volume, (st->settings_sel == 0) ? amber : dim, rgb565(22, 30, 48));

        // Row 1: Brightness
        if (st->settings_sel == 1) fb_pill_3d(34, 88, 172, 38, 10, rgb565(18, 38, 30), green, true);
        fb_text_centered(93, bline, 2, (st->settings_sel == 1) ? green : muted);
        fb_bar_3d(48, 112, 144, 9, st->brightness, (st->settings_sel == 1) ? green : dim, rgb565(22, 30, 48));

        // Row 2: Auto-Answer
        if (st->settings_sel == 2) {
            uint16_t abdr = st->auto_answer ? green : amber;
            fb_pill_3d(34, 130, 172, 28, 10, st->auto_answer ? rgb565(18, 42, 32) : rgb565(36, 30, 22), abdr, true);
        }
        fb_text_centered(137, aline, 2,
                         (st->settings_sel == 2) ? (st->auto_answer ? green : amber) : muted);

        fb_text_centered(166, "TAP:SWITCH", 1, muted);
        fb_text_centered(181, "< > ADJUST", 2, white);
        fb_page_dots(UI_PAGE_SETTINGS, cyan, dim);
    } else {
        // UI_PAGE_INFO
        const char *sip_lbl = "SIP NOT SET";
        uint16_t sip_col = blue;
        if (st->sip_state == SIP_STATE_REGISTERED) { sip_lbl = "SIP READY"; sip_col = green; }
        else if (st->sip_state == SIP_STATE_REGISTERING) { sip_lbl = "SIP REG..."; sip_col = amber; }
        else if (st->sip_state == SIP_STATE_REG_FAILED) { sip_lbl = "SIP ERROR"; sip_col = red; }

        fb_text_centered(32, "AIPBX CLIENT", 2, cyan);
        fb_pill_3d(28, 58, 184, 78, 16, card_bg, sip_col, true);
        fb_text_centered(66, sip_lbl, 2, sip_col);
        int sc = (strlen(st->sip_ext) > 9) ? 2 : 3;
        fb_text_centered(98, st->sip_ext[0] ? st->sip_ext : "---", sc, white);
        fb_text_centered(146, st->ip_addr[0] ? st->ip_addr : "0.0.0.0", 2, muted);

        if (st->missed_calls > 0) {
            fb_pill_3d(52, 172, 136, 24, 12, rgb565(170, 26, 36), red, true);
            char mbuf[20];
            snprintf(mbuf, sizeof(mbuf), "%u MISSED", (unsigned)st->missed_calls);
            fb_text_centered(177, mbuf, 2, white);
        } else {
            char bat[24];
            snprintf(bat, sizeof(bat), "BAT %u%%%s", st->battery_pct, st->is_charging ? " CHG" : "");
            fb_text_centered(177, bat, 2, st->is_charging ? green : muted);
        }
        fb_page_dots(UI_PAGE_INFO, cyan, dim);
    }
    s_draw_target = s_fb;
}

// --- Vertical Drag Compositor ---

static void composite_vdrag_frame(const app_state_t *st, int dy)
{
    if (!s_page_a || !s_page_b) return;
    if (dy < -DISPLAY_HEIGHT) dy = -DISPLAY_HEIGHT;
    if (dy > DISPLAY_HEIGHT) dy = DISPLAY_HEIGHT;

    const size_t row_bytes = DISPLAY_WIDTH * sizeof(uint16_t);
    int split_y;
    if (dy <= 0) {
        int shift = -dy;
        int a_rows = DISPLAY_HEIGHT - shift;
        if (a_rows > 0) memcpy(s_fb, s_page_a + shift * DISPLAY_WIDTH, (size_t)a_rows * row_bytes);
        if (shift > 0)  memcpy(s_fb + a_rows * DISPLAY_WIDTH, s_page_b, (size_t)shift * row_bytes);
        split_y = a_rows;
    } else {
        int shift = dy;
        int a_rows = DISPLAY_HEIGHT - shift;
        if (shift > 0)  memcpy(s_fb, s_page_b + a_rows * DISPLAY_WIDTH, (size_t)shift * row_bytes);
        if (a_rows > 0) memcpy(s_fb + shift * DISPLAY_WIDTH, s_page_a, (size_t)a_rows * row_bytes);
        split_y = shift;
    }

    s_draw_target = s_fb;
    if (split_y > 2 && split_y < DISPLAY_HEIGHT - 2) {
        fb_rect_blend(28, split_y - 2, DISPLAY_WIDTH - 56, 4, rgb565(4, 8, 16), 140);
        fb_rect(28, split_y - 1, DISPLAY_WIDTH - 56, 2, rgb565(90, 130, 190));
    }

    uint16_t ring_col = (abs(dy) >= DISPLAY_HEIGHT / 2)
        ? get_page_ring_color(st, s_drag_page_b)
        : get_page_ring_color(st, s_drag_page_a);
    fb_ring_3d(120, 120, 112, 119, ring_col);
    panel_flush_fb();
}

void ui_display_drag_update(const app_state_t *st, int dy)
{
    if (!s_panel || !s_fb || !s_page_a || !s_page_b || !st) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int dir = (dy <= 0) ? -1 : 1;
    if (!s_drag_cached || s_drag_is_horiz || s_drag_dir != dir || s_drag_page_a != st->ui_page) {
        s_drag_is_horiz = false;
        s_drag_dir = dir;
        s_drag_page_a = st->ui_page;
        int nb = ((int)st->ui_page + ((dir < 0) ? +1 : -1)) % UI_PAGE_COUNT;
        if (nb < 0) nb += UI_PAGE_COUNT;
        s_drag_page_b = (ui_page_t)nb;

        render_idle_page_content(s_page_a, st, s_drag_page_a, false, -1);
        render_idle_page_content(s_page_b, st, s_drag_page_b, false, -1);
        s_drag_cached = true;
    }

    composite_vdrag_frame(st, dy);
    xSemaphoreGive(s_lock);
}

void ui_display_drag_finish(const app_state_t *st, int dy, bool commit)
{
    if (!s_panel || !s_fb || !s_page_a || !s_page_b || !st) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (!s_drag_cached || s_drag_is_horiz) {
        int dir = (dy <= 0) ? -1 : 1;
        s_drag_is_horiz = false;
        s_drag_dir = dir;
        s_drag_page_a = st->ui_page;
        int nb = ((int)st->ui_page + ((dir < 0) ? +1 : -1)) % UI_PAGE_COUNT;
        if (nb < 0) nb += UI_PAGE_COUNT;
        s_drag_page_b = (ui_page_t)nb;
        render_idle_page_content(s_page_a, st, s_drag_page_a, false, -1);
        render_idle_page_content(s_page_b, st, s_drag_page_b, false, -1);
        s_drag_cached = true;
    }

    int target = commit ? ((dy <= 0) ? -DISPLAY_HEIGHT : DISPLAY_HEIGHT) : 0;
    const int steps = 7;
    for (int i = 1; i <= steps; i++) {
        float p = (float)i / (float)steps;
        float inv = 1.0f - p;
        float ease = 1.0f - inv * inv * inv;
        int cur_y = dy + (int)((float)(target - dy) * ease);
        composite_vdrag_frame(st, cur_y);
    }

    s_drag_cached = false;
    xSemaphoreGive(s_lock);
}

// --- Horizontal Drag Compositor (Recents & Phonebook) ---

static void composite_hdrag_frame(const app_state_t *st, int dx)
{
    if (!s_page_a || !s_page_b) return;
    if (dx < -DISPLAY_WIDTH) dx = -DISPLAY_WIDTH;
    if (dx > DISPLAY_WIDTH) dx = DISPLAY_WIDTH;

    int split_x;
    if (dx <= 0) {
        int shift = -dx;
        int a_cols = DISPLAY_WIDTH - shift;
        for (int y = 0; y < DISPLAY_HEIGHT; y++) {
            uint16_t *dst = s_fb + y * DISPLAY_WIDTH;
            const uint16_t *ra = s_page_a + y * DISPLAY_WIDTH;
            const uint16_t *rb = s_page_b + y * DISPLAY_WIDTH;
            if (a_cols > 0) memcpy(dst, ra + shift, (size_t)a_cols * sizeof(uint16_t));
            if (shift > 0)  memcpy(dst + a_cols, rb, (size_t)shift * sizeof(uint16_t));
        }
        split_x = a_cols;
    } else {
        int shift = dx;
        int a_cols = DISPLAY_WIDTH - shift;
        for (int y = 0; y < DISPLAY_HEIGHT; y++) {
            uint16_t *dst = s_fb + y * DISPLAY_WIDTH;
            const uint16_t *ra = s_page_a + y * DISPLAY_WIDTH;
            const uint16_t *rb = s_page_b + y * DISPLAY_WIDTH;
            if (shift > 0)  memcpy(dst, rb + a_cols, (size_t)shift * sizeof(uint16_t));
            if (a_cols > 0) memcpy(dst + shift, ra, (size_t)a_cols * sizeof(uint16_t));
        }
        split_x = shift;
    }

    s_draw_target = s_fb;
    if (split_x > 2 && split_x < DISPLAY_WIDTH - 2) {
        fb_rect_blend(split_x - 2, 28, 4, DISPLAY_HEIGHT - 56, rgb565(4, 8, 16), 140);
        fb_rect(split_x - 1, 28, 2, DISPLAY_HEIGHT - 56, rgb565(90, 130, 190));
    }
    fb_ring_3d(120, 120, 112, 119, get_page_ring_color(st, st->ui_page));
    panel_flush_fb();
}

void ui_display_hdrag_update(const app_state_t *st, int dx, int item_count)
{
    if (!s_panel || !s_fb || !s_page_a || !s_page_b || !st || item_count <= 1) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    int dir = (dx <= 0) ? -1 : 1;
    if (!s_drag_cached || !s_drag_is_horiz || s_drag_dir != dir || s_drag_page_a != st->ui_page) {
        s_drag_is_horiz = true;
        s_drag_dir = dir;
        s_drag_page_a = st->ui_page;

        int cur_idx = (st->ui_page == UI_PAGE_RECENTS) ? st->recent_idx : st->phonebook_idx;
        if (cur_idx < 0 || cur_idx >= item_count) cur_idx = 0;
        int next_idx = (cur_idx + ((dir < 0) ? +1 : -1)) % item_count;
        if (next_idx < 0) next_idx += item_count;

        render_idle_page_content(s_page_a, st, st->ui_page, false, cur_idx);
        render_idle_page_content(s_page_b, st, st->ui_page, false, next_idx);
        s_drag_cached = true;
    }

    composite_hdrag_frame(st, dx);
    xSemaphoreGive(s_lock);
}

void ui_display_hdrag_finish(const app_state_t *st, int dx, bool commit, int item_count)
{
    if (!s_panel || !s_fb || !s_page_a || !s_page_b || !st || item_count <= 1) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (s_drag_cached && s_drag_is_horiz) {
        int target = commit ? ((dx <= 0) ? -DISPLAY_WIDTH : DISPLAY_WIDTH) : 0;
        const int steps = 6;
        for (int i = 1; i <= steps; i++) {
            float p = (float)i / (float)steps;
            float inv = 1.0f - p;
            float ease = 1.0f - inv * inv * inv;
            int cur_x = dx + (int)((float)(target - dx) * ease);
            composite_hdrag_frame(st, cur_x);
        }
    }
    s_drag_cached = false;
    xSemaphoreGive(s_lock);
}

// --- Animated 3D Call Screens ---

void ui_display_render_call_anim(const app_state_t *st, uint32_t frame, uint8_t mic_lvl, uint8_t spk_lvl)
{
    if (!s_panel || !s_fb || !st) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_drag_cached = false;
    s_draw_target = s_fb;

    uint16_t white = rgb565(245, 248, 255);
    uint16_t muted = rgb565(145, 162, 190);
    uint16_t cyan = rgb565(40, 205, 245);
    uint16_t green = rgb565(34, 215, 102);
    uint16_t amber = rgb565(245, 165, 20);
    uint16_t red = rgb565(235, 58, 64);
    uint16_t dim = rgb565(42, 56, 82);

    fb_fill_bg();

    if (st->call_state == CALL_STATE_RINGING_IN) {
        // 3 expanding sonar radar rings blended softly over the 3D background
        for (int k = 0; k < 3; k++) {
            int r = (int)((frame * 5 + k * 38) % 110);
            if (r > 18) {
                uint8_t a = (uint8_t)(200 - (r * 175 / 110));
                int r_in2 = (r - 2) * (r - 2);
                int r_out2 = r * r;
                for (int y = 110 - r; y <= 110 + r; y++) {
                    int dy = y - 110;
                    int dy2 = dy * dy;
                    for (int x = 120 - r; x <= 120 + r; x++) {
                        int dx = x - 120;
                        int d2 = dx * dx + dy2;
                        if (d2 >= r_in2 && d2 <= r_out2) {
                            fb_pixel_blend(x, y, green, a);
                        }
                    }
                }
            }
        }
        fb_ring_3d(120, 120, 113, 119, green);

        fb_text_centered(32, "INCOMING", 2, green);
        int sc = (strlen(st->peer_id) > 9) ? 2 : 3;
        fb_text_centered(74, st->peer_id[0] ? st->peer_id : "UNKNOWN", sc, white);

        // Two glossy 3D spherical glass buttons: Left = Red Reject (X), Right = Green Answer (OK)
        fb_button_3d(74, 166, 28, red);
        fb_text_at(67, 156, "X", 3, white);
        fb_text_at(50, 199, "DENY", 1, muted);

        fb_button_3d(166, 166, 28, green);
        fb_text_at(149, 159, "OK", 2, white);
        fb_text_at(148, 199, "ANS", 1, muted);
    } else if (st->call_state == CALL_STATE_CALLING_OUT) {
        // Rotating 3D cyan orbital arc
        float start_deg = (float)((frame * 18) % 360);
        fb_arc_deg_3d(120, 120, 111, 119, start_deg, 100.0f, cyan, rgb565(22, 34, 54), true);

        const char *dots[4] = {"CALLING", "CALLING.", "CALLING..", "CALLING..."};
        fb_text_centered(46, dots[(frame / 5) % 4], 2, cyan);
        fb_pill_3d(30, 86, 180, 48, 16, rgb565(20, 32, 54), cyan, true);
        int sc = (strlen(st->peer_id) > 9) ? 2 : 3;
        fb_text_centered(99, st->peer_id[0] ? st->peer_id : "...", sc, white);
        fb_text_centered(164, "TAP TO CANCEL", 2, muted);
    } else if (st->call_state == CALL_STATE_IN_CALL) {
        fb_ring_3d(120, 120, 112, 119, st->call_muted ? red : green);

        char dur[16];
        snprintf(dur, sizeof(dur), "%02lu:%02lu",
                 (unsigned long)(st->call_duration_sec / 60),
                 (unsigned long)(st->call_duration_sec % 60));

        fb_text_centered(26, st->call_muted ? "MUTED" : "IN CALL", 2, st->call_muted ? red : green);
        fb_text_centered(52, st->peer_id[0] ? st->peer_id : "ACTIVE", 2, white);
        fb_text_centered(76, dur, 3, cyan);

        // 9-bar 3D Luminous EQ Audio Visualizer (gradient + glowing tips + shadow)
        static const uint8_t env[9] = {45, 70, 90, 100, 100, 100, 90, 70, 45};
        uint8_t active_lvl = (spk_lvl >= mic_lvl) ? spk_lvl : mic_lvl;
        uint16_t bar_col = st->call_muted ? red : ((spk_lvl >= mic_lvl) ? green : cyan);
        uint16_t bar_hi = rgb565_lerp(bar_col, white, 150);
        uint16_t bar_lo = rgb565_scale(bar_col, 155);
        int base_x = 58;
        int center_y = 132;
        for (int i = 0; i < 9; i++) {
            int wave = (int)(sinf((float)frame * 0.45f + (float)i * 0.9f) * 6.0f);
            int h = 4 + ((int)active_lvl * env[i] * 34) / 10000 + (active_lvl > 5 ? wave : 0);
            if (h < 4) h = 4;
            if (h > 42) h = 42;
            int bx = base_x + i * 14;
            int by = center_y - h / 2;
            // Drop shadow behind bar
            fb_rect_blend(bx + 2, by + 2, 9, h, rgb565(2, 4, 10), 130);
            if (active_lvl > 4) {
                // 3D cylindrical vertical bar (bright core + shaded right edge + glowing top/bottom caps)
                fb_rect(bx, by, 9, h, bar_col);
                fb_rect(bx + 1, by, 3, h, bar_hi);
                fb_rect(bx + 7, by, 2, h, bar_lo);
                fb_rect(bx, by, 9, 2, white);
                fb_rect(bx, by + h - 2, 9, 2, bar_hi);
            } else {
                fb_rect(bx, by, 9, h, dim);
            }
        }

        char vol_str[16];
        snprintf(vol_str, sizeof(vol_str), "VOL %u%%", st->volume);
        fb_text_centered(161, vol_str, 1, amber);
        fb_bar_3d(58, 173, 124, 8, st->volume, amber, dim);
        fb_text_centered(192, "<>:MUTE  TAP:END", 1, muted);
    }

    panel_flush_fb();
    xSemaphoreGive(s_lock);
}

void ui_display_render(const app_state_t *st)
{
    if (!s_panel || !s_fb || !st) return;

    if (st->call_state != CALL_STATE_IDLE) {
        ui_display_render_call_anim(st, 0, 0, 0);
        return;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_drag_cached = false;
    s_draw_target = s_fb;

    uint16_t white = rgb565(245, 248, 255);
    uint16_t muted = rgb565(145, 162, 190);
    uint16_t cyan = rgb565(40, 205, 245);
    uint16_t amber = rgb565(245, 165, 20);

    if (st->net_state == NET_STATE_STA_CONNECTED) {
        render_idle_page_content(s_fb, st, st->ui_page, true, -1);
        panel_flush_fb();
        xSemaphoreGive(s_lock);
        return;
    }

    fb_fill_bg();
    fb_ring_3d(120, 120, 112, 119, (st->net_state == NET_STATE_AP_SETUP) ? amber : cyan);

    if (st->net_state == NET_STATE_AP_SETUP) {
        fb_text_centered(40, "WIFI SETUP", 2, amber);
        fb_text_centered(78, "JOIN HOTSPOT:", 1, muted);
        fb_pill_3d(32, 94, 176, 30, 12, rgb565(22, 32, 54), amber, true);
        fb_text_centered(102, st->ap_ssid[0] ? st->ap_ssid : "AIPBX-BOX", 2, white);
        fb_text_centered(140, "OPEN BROWSER:", 1, muted);
        fb_text_centered(158, st->ip_addr[0] ? st->ip_addr : "192.168.4.1", 2, cyan);
    } else {
        fb_text_centered(58, "AIPBX BOX", 3, cyan);
        fb_pill_3d(36, 102, 168, 32, 12, rgb565(22, 32, 54), cyan, true);
        fb_text_centered(111, "CONNECTING...", 2, white);
        if (st->sta_ssid[0]) fb_text_centered(150, st->sta_ssid, 2, muted);
    }

    panel_flush_fb();
    xSemaphoreGive(s_lock);
}
