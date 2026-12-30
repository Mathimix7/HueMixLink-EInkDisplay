#pragma once

// =============================================================================
// ESP32 -> Waveshare 7.5" (B) V2 800x480 3-Color e-Paper Pin Configuration
// =============================================================================
//
// Uncomment WAVESHARE_ESP32_DRIVER_BOARD if you are using the official
// Waveshare "e-Paper ESP32 Driver Board". Otherwise, the default VSPI pins
// for a standard ESP32 DevKit / WROOM-32 board are used.
//
// #define WAVESHARE_ESP32_DRIVER_BOARD

#ifdef WAVESHARE_ESP32_DRIVER_BOARD
// Waveshare e-Paper ESP32 Driver Board (fixed on-board routing)
constexpr int EPD_SCK_PIN  = 13;
constexpr int EPD_MOSI_PIN = 14;
constexpr int EPD_CS_PIN   = 15;
constexpr int EPD_RST_PIN  = 26;
constexpr int EPD_DC_PIN   = 27;
constexpr int EPD_BUSY_PIN = 25;
constexpr int EPD_PWR_PIN  = -1; // Powered directly on board
#else
// Standard ESP32-WROOM-32D (VSPI default pins)
// Wire the Waveshare e-Paper HAT / panel as follows:
//   VCC  -> 3V3
//   GND  -> GND
//   DIN  -> GPIO 23 (SPI MOSI)
//   CLK  -> GPIO 18 (SPI SCK)
//   CS   -> GPIO 5  (Chip select)
//   DC   -> GPIO 17 (Data / Command)
//   RST  -> GPIO 16 (Hardware reset)
//   BUSY -> GPIO 4  (Busy status input)
//   PWR  -> GPIO 25 (HAT power enable)
constexpr int EPD_SCK_PIN  = 18;
constexpr int EPD_MOSI_PIN = 23;
constexpr int EPD_CS_PIN   = 5;
constexpr int EPD_RST_PIN  = 16;
constexpr int EPD_DC_PIN   = 17;
constexpr int EPD_BUSY_PIN = 4;
constexpr int EPD_PWR_PIN  = 25;
#endif

// Physical button (active-HIGH, same wiring as all other HueMix-Link devices)
// Single press: Pair (1x HELLO when unpaired) / Force refresh (when paired)
// Double press: OTA mode (stays awake 30s)
// Long press (5s): Factory reset
constexpr int PIN_RESET = 14;
