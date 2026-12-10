#pragma once
#include <Arduino.h>

// ---- Display ----
#define LCD_W 368
#define LCD_H 448
#define LCD_SCK 11
#define LCD_D0 4
#define LCD_D1 5
#define LCD_D2 6
#define LCD_D3 7
#define LCD_CS 12
#define V2_X_OFFSET 16   // CO5300 panels have a 16-column offset

// ---- I2C ----
#define I2C_SDA 15
#define I2C_SCL 14
#define I2C_FREQ 400000
#define ADDR_TCA9554 0x20
#define ADDR_AXP2101 0x34
#define ADDR_ES8311  0x18
#define ADDR_QMI8658 0x6B
#define ADDR_PCF85063 0x51
#define ADDR_FT3168  0x38   // V1 touch
#define ADDR_CST820  0x15   // V2 touch

// ---- TCA9554 pins ----
#define EXIO_LCD_RST 0
#define EXIO_TOUCH_RST 1
#define EXIO_LCD_PWR 2
#define EXIO_SD_CS   7

// ---- Audio ----
#define I2S_MCLK 16
#define I2S_BCLK 9
#define I2S_WS   45
#define I2S_DOUT 8
#define I2S_DIN  10
#define PIN_PA_EN 46     // speaker amplifier enable (Waveshare BSP: BSP_POWER_AMP_IO), not on the expander
#define REC_SAMPLE_RATE 16000
#define TTS_SAMPLE_RATE 24000   // Kokoro output rate

// ---- SD (SD_MMC 1-bit) ----
#define SD_CLK 2
#define SD_CMD 1
#define SD_D0  3

#define PIN_BOOT 0
#define PIN_TOUCH_INT 21

// POSIX TZ rule for the UK: GMT, switching to BST on the last Sundays of March / October
#define TZ_UK "GMT0BST,M3.5.0/1,M10.5.0"

// ---- UI safe area (55 px glass radius) ----
#define UI_SAFE 24
#define UI_STATUS_H 34

enum class PanelRev : uint8_t { V1_SH8601_FT3168, V2_CO5300_CST820 };

// Core pinning
#define CORE_UI 1
#define CORE_NET 0
