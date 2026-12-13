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

// SignalK server (the Pi). Resolved as SK_HOST.local over mDNS.
#ifndef SK_HOST
#define SK_HOST            "trainapi4"
#endif
#define SK_PORT            3000
#define SK_MIN_PERIOD_MS   200     // per-path update cap requested from the server
#define SK_RECONNECT_MS    5000    // socket reconnect cadence
#define SK_PING_MS         15000   // heartbeat ping; 2 missed pongs drop the socket
#define SK_PONG_MS         3000
#define SK_RELOOKUP_MS     30000   // stream down this long → look the Pi up again
#define STALE_S            5       // grey a value out after this long with no update

// SailinGrace app (laptop), polled for its live state: GET /api/state.
// Resolved as SG_HOST.local over mDNS. The app must listen on the LAN
// (uvicorn --host 0.0.0.0), not just 127.0.0.1.
#ifndef SG_HOST
#define SG_HOST            "TrainAThought"
#endif
#define SG_PORT            8100
#define SG_POLL_MS         1000
#define SG_RELOOKUP_FAILS  5       // connect errors in a row → look the laptop up again
