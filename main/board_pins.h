#pragma once

#include "driver/gpio.h"

// Verified pinout for Spotpear ESP32-S3-1.28-BOX (PCB: ESP32S3-AI-BOX-1.28)

// Power latch (MUST be driven HIGH on boot to stay powered on battery)
#define PIN_POWER_LATCH         GPIO_NUM_3

// User controls & status LED
#define PIN_BOOT_BUTTON         GPIO_NUM_0
#define PIN_RGB_LED             GPIO_NUM_48

// Battery monitoring
#define PIN_BATTERY_ADC         GPIO_NUM_1   // ADC1_CHANNEL_0
#define PIN_BATTERY_CHARGING    GPIO_NUM_41

// Display (1.28" 240x240 Round GC9A01 via SPI)
#define DISPLAY_WIDTH           240
#define DISPLAY_HEIGHT          240
#define PIN_LCD_SCLK            GPIO_NUM_4
#define PIN_LCD_MOSI            GPIO_NUM_2
#define PIN_LCD_CS              GPIO_NUM_5
#define PIN_LCD_DC              GPIO_NUM_47
#define PIN_LCD_RST             GPIO_NUM_38
#define PIN_LCD_BL              GPIO_NUM_42
#define LCD_BL_INVERTED         1
#define LCD_SPI_HZ              (40 * 1000 * 1000)

// Audio Codec (ES8311 + Class-D PA)
#define PIN_AUDIO_MCLK          GPIO_NUM_16
#define PIN_AUDIO_WS            GPIO_NUM_45
#define PIN_AUDIO_BCLK          GPIO_NUM_9
#define PIN_AUDIO_DIN           GPIO_NUM_10  // Mic -> ESP32
#define PIN_AUDIO_DOUT          GPIO_NUM_8   // ESP32 -> Speaker
#define PIN_AUDIO_PA_EN         GPIO_NUM_46
#define PIN_AUDIO_I2C_SDA       GPIO_NUM_15
#define PIN_AUDIO_I2C_SCL       GPIO_NUM_14

// Optional Capacitive Touch (CST816D)
#define PIN_TP_SDA              GPIO_NUM_11
#define PIN_TP_SCL              GPIO_NUM_7
#define PIN_TP_RST              GPIO_NUM_6
#define PIN_TP_INT              GPIO_NUM_12
