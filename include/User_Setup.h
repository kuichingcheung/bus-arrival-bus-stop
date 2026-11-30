#pragma once

// TFT_eSPI configuration for the ES3C28P 2.8" ILI9341V panel.
// Forced in via platformio.ini (-include). Keep this file as plain macros.

#define USER_SETUP_ID 280
#define DISABLE_ALL_LIBRARY_WARNINGS
#define ILI9341_DRIVER

// On-module 4-wire SPI. Reset is tied to the ESP32-S3 EN/CHIP_PU pin.
#define TFT_MISO 13
#define TFT_MOSI 11
#define TFT_SCLK 12
#define TFT_CS   10
#define TFT_DC   46
#define TFT_RST  -1
#define TFT_BL   45
#define TFT_BACKLIGHT_ON HIGH

// LCDWIKI init for this IPS panel: blue/red swapped, display inversion on.
// If colours look negative, comment out TFT_INVERSION_ON.
// If red and blue are swapped, comment out TFT_RGB_ORDER.
#define TFT_RGB_ORDER TFT_BGR
#define TFT_INVERSION_ON

#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4

// On-board traces, not a flying lead. 40 MHz is the panel's SPI target.
// Drop to 27000000 if the image ever tears.
#define SPI_FREQUENCY 40000000
#define SPI_READ_FREQUENCY 20000000

// ESP32-S3 general-purpose SPI is GPSPI2. Arduino calls that bus FSPI and
// numbers it 0, but the register block is index 2. TFT_eSPI's default
// SPI_PORT FSPI writes address 0x10 and panics in tft.init(). USE_FSPI_PORT
// keeps the Arduino bus at FSPI and the registers at index 2.
// The macro is passed with -DUSE_FSPI_PORT so the library is rebuilt.
#ifndef USE_FSPI_PORT
#define USE_FSPI_PORT
#endif
#define SUPPORT_TRANSACTIONS
