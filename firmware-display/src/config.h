#pragma once
// ESP32-2432S028 pin map (this board revision: audio enable on GPIO4, RGB red
// on GPIO22). Display and touch sit on separate SPI buses.

// Display — ILI9341 on HSPI
#define TFT_SCK            14
#define TFT_MOSI           13
#define TFT_MISO           12
#define TFT_CS             15
#define TFT_DC              2
#define TFT_RST            -1
#define TFT_BL             21      // backlight, active HIGH

// Touch — XPT2046 on VSPI
#define TOUCH_SCK          25
#define TOUCH_MOSI         32
#define TOUCH_MISO         39      // input-only pin
#define TOUCH_CS           33
#define TOUCH_IRQ          36      // input-only; don't trust IRQ alone

// RGB LED, active LOW
#define RGB_R              22
#define RGB_G              16
#define RGB_B              17

// Speaker amp enable, active LOW — held HIGH (off): no audio yet
#define AUDIO_EN            4
