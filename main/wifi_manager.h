#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t authmode;
} wifi_scan_item_t;

esp_err_t wifi_manager_init(void);
esp_err_t wifi_manager_start(void);
esp_err_t wifi_manager_enter_ap_setup(void);
bool wifi_manager_is_ap_mode(void);
int wifi_manager_scan(wifi_scan_item_t *items, int max_items);

#ifdef __cplusplus
}
#endif
