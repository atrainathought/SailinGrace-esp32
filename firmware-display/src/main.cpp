// SailinGrace bench instrument display — stage 1 bring-up.
//
// Proves the pin map: draws a colour/orientation test screen, shows raw and
// mapped touch coordinates (and paints where you touch), cycles the RGB LED,
// and prints touches on serial (115200).

#include <Arduino.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "config.h"

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 panel;
  lgfx::Bus_SPI       bus;
  lgfx::Light_PWM     light;
  lgfx::Touch_XPT2046 touch;

 public:
  LGFX() {
    {
      auto cfg = bus.config();
      cfg.spi_host   = HSPI_HOST;
      cfg.spi_mode   = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read  = 16000000;
      cfg.pin_sclk   = TFT_SCK;
      cfg.pin_mosi   = TFT_MOSI;
      cfg.pin_miso   = TFT_MISO;
      cfg.pin_dc     = TFT_DC;
      bus.config(cfg);
      panel.setBus(&bus);
    }
    {
      auto cfg = panel.config();
      cfg.pin_cs        = TFT_CS;
      cfg.pin_rst       = TFT_RST;
      cfg.pin_busy      = -1;
      cfg.panel_width   = 240;
      cfg.panel_height  = 320;
      cfg.readable      = true;
      cfg.bus_shared    = false;
      panel.config(cfg);
    }
    {
      auto cfg = light.config();
      cfg.pin_bl      = TFT_BL;
      cfg.invert      = false;          // active HIGH
      cfg.freq        = 12000;
      cfg.pwm_channel = 7;
      light.config(cfg);
      panel.setLight(&light);
    }
    {
      auto cfg = touch.config();
      cfg.spi_host   = VSPI_HOST;
      cfg.freq       = 1000000;
      cfg.pin_sclk   = TOUCH_SCK;
      cfg.pin_mosi   = TOUCH_MOSI;
      cfg.pin_miso   = TOUCH_MISO;
      cfg.pin_cs     = TOUCH_CS;
      cfg.pin_int    = TOUCH_IRQ;
      cfg.bus_shared = false;
      // Raw ADC range, from corner presses on this board. The raw y axis runs
      // right-to-left in landscape, so y_min > y_max un-mirrors it.
      cfg.x_min = 300;  cfg.x_max = 3900;
      cfg.y_min = 3800; cfg.y_max = 200;
      cfg.offset_rotation = 0;
      touch.config(cfg);
      panel.setTouch(&touch);
    }
    setPanel(&panel);
  }
};

static LGFX lcd;

static void rgb(bool r, bool g, bool b) {   // active LOW
  digitalWrite(RGB_R, r ? LOW : HIGH);
  digitalWrite(RGB_G, g ? LOW : HIGH);
  digitalWrite(RGB_B, b ? LOW : HIGH);
}

static void testScreen() {
  const int w = lcd.width(), h = lcd.height();
  lcd.fillScreen(TFT_BLACK);
  lcd.setFont(&fonts::Font2);
  // Colour bars: if red/blue are swapped, the panel needs rgb_order flipped.
  const uint16_t bars[] = {TFT_RED, TFT_GREEN, TFT_BLUE, TFT_WHITE};
  const char*    names[] = {"RED", "GREEN", "BLUE", "WHITE"};
  for (int i = 0; i < 4; i++) {
    lcd.fillRect(i * w / 4, 0, w / 4, 40, bars[i]);
    lcd.setTextColor(i == 3 ? TFT_BLACK : TFT_WHITE);
    lcd.drawCenterString(names[i], i * w / 4 + w / 8, 14);
  }
  lcd.drawRect(0, 0, w, h, TFT_YELLOW);        // full-frame border: checks offsets
  lcd.setTextColor(TFT_YELLOW);
  lcd.drawString("TL", 4, 44);
  lcd.drawRightString("BR", w - 4, h - 20);
  lcd.setTextColor(TFT_WHITE);
  lcd.drawCenterString("SailinGrace display bring-up", w / 2, 70);
  lcd.drawCenterString("touch anywhere", w / 2, 92);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nSailinGrace display bring-up");

  pinMode(AUDIO_EN, OUTPUT);  digitalWrite(AUDIO_EN, HIGH);   // amp off
  pinMode(RGB_R, OUTPUT); pinMode(RGB_G, OUTPUT); pinMode(RGB_B, OUTPUT);
  rgb(false, false, false);

  lcd.init();
  lcd.setRotation(1);                          // landscape, 320x240
  lcd.setBrightness(200);
  Serial.printf("display %dx%d\n", lcd.width(), lcd.height());
  testScreen();
}

void loop() {
  static unsigned long lastLed = 0;
  static uint8_t ledStep = 0;
  if (millis() - lastLed >= 700) {             // R → G → B → off
    lastLed = millis();
    ledStep = (ledStep + 1) % 4;
    rgb(ledStep == 0, ledStep == 1, ledStep == 2);
  }

  lgfx::touch_point_t raw;
  int32_t x, y;
  if (lcd.getTouchRaw(&raw, 1) && lcd.getTouch(&x, &y)) {
    lcd.fillCircle(x, y, 3, TFT_CYAN);
    char buf[48];
    snprintf(buf, sizeof(buf), "raw %4d,%4d  xy %3ld,%3ld ", raw.x, raw.y, (long)x, (long)y);
    lcd.setTextColor(TFT_WHITE, TFT_BLACK);
    lcd.drawString(buf, 8, lcd.height() - 40);
    static unsigned long lastPrint = 0;
    if (millis() - lastPrint > 150) {
      lastPrint = millis();
      Serial.printf("touch %s\n", buf + 0);
    }
  }
  delay(10);
}
