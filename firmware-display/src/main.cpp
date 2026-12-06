// SailinGrace bench instrument display — stage 2: SignalK data flow.
//
// Joins WiFi, resolves the Pi (SK_HOST.local) over mDNS, opens the SignalK
// WebSocket with subscribe=none, then subscribes to the instrument paths it
// shows. The data-flow screen lists each path: value (converted from SI),
// update rate, $source and age — enough to see data moving bus → Pi → here.
// Read-only: never writes to the server.
//
// RGB LED: red = no WiFi · blue = WiFi, no SignalK · green = data flowing ·
// yellow = SignalK connected but no data in 5 s.

#include <Arduino.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebSocketsClient.h>
#include <ArduinoJson.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include "config.h"
#include "secrets.h"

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


// ── Instrument table ──────────────────────────────────────────────────
enum Kind : uint8_t { SPEED, ANGLE, ANGLE_REL, DEPTH, POS };

struct Item {
  const char* path;
  const char* label;
  Kind        kind;
  float       value;
  float       lat, lon;
  char        src[20];
  uint32_t    lastMs;       // 0 = never seen
  uint16_t    count;        // updates since the last rate tick
  float       rate;         // updates/s
};

static Item items[] = {
  {"navigation.speedThroughWater",      "STW", SPEED},
  {"environment.wind.speedApparent",    "AWS", SPEED},
  {"environment.wind.angleApparent",    "AWA", ANGLE_REL},
  {"environment.wind.speedTrue",        "TWS", SPEED},
  {"environment.wind.angleTrueWater",   "TWA", ANGLE_REL},
  {"navigation.headingMagnetic",        "HDG", ANGLE},
  {"navigation.speedOverGround",        "SOG", SPEED},
  {"navigation.courseOverGroundTrue",   "COG", ANGLE},
  {"environment.depth.belowTransducer", "DPT", DEPTH},
  {"navigation.position",               "POS", POS},
};
static const int N_ITEMS = sizeof(items) / sizeof(items[0]);

// ── Connection state ──────────────────────────────────────────────────
static WebSocketsClient ws;
static bool     wsBegun   = false;
static bool     wsUp      = false;
static IPAddress skIp;
static uint32_t lastResolveMs = 0;
static uint32_t msgCount  = 0;     // deltas since the last rate tick
static float    msgRate   = 0;
static uint32_t lastDataMs = 0;
static uint32_t lastRateMs = 0;

static Item* findItem(const char* path) {
  for (int i = 0; i < N_ITEMS; i++) if (strcmp(items[i].path, path) == 0) return &items[i];
  return nullptr;
}

static void handleDelta(uint8_t* payload, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;
  JsonArray updates = doc["updates"];
  if (updates.isNull()) return;                // hello message, etc.
  msgCount++;
  const uint32_t now = millis();
  for (JsonObject u : updates) {
    const char* src = u["$source"] | "";
    for (JsonObject v : u["values"].as<JsonArray>()) {
      Item* it = findItem(v["path"] | "");
      if (!it) continue;
      if (it->kind == POS) {
        if (!v["value"]["latitude"].is<float>()) continue;
        it->lat = v["value"]["latitude"];
        it->lon = v["value"]["longitude"];
      } else {
        if (!v["value"].is<float>()) continue;
        it->value = v["value"];
      }
      strlcpy(it->src, src, sizeof(it->src));
      it->lastMs = now;
      it->count++;
      lastDataMs = now;
    }
  }
}

static void subscribe() {
  JsonDocument doc;
  doc["context"] = "vessels.self";
  JsonArray subs = doc["subscribe"].to<JsonArray>();
  for (int i = 0; i < N_ITEMS; i++) {
    JsonObject s = subs.add<JsonObject>();
    s["path"] = items[i].path;
    s["policy"] = "instant";
    s["minPeriod"] = SK_MIN_PERIOD_MS;
  }
  String out;
  serializeJson(doc, out);
  ws.sendTXT(out);
  Serial.printf("SignalK: subscribed to %d paths\n", N_ITEMS);
}

static void wsEvent(WStype_t type, uint8_t* payload, size_t len) {
  switch (type) {
    case WStype_CONNECTED:
      wsUp = true;
      Serial.println("SignalK: connected");
      subscribe();
      break;
    case WStype_DISCONNECTED:
      if (wsUp) Serial.println("SignalK: disconnected");
      wsUp = false;
      break;
    case WStype_TEXT:
      handleDelta(payload, len);
      break;
    default:
      break;
  }
}

// Resolve SK_HOST over mDNS (retried until it works), then start the socket.
static void ensureSignalK() {
  if (wsBegun || WiFi.status() != WL_CONNECTED) return;
  if (lastResolveMs && millis() - lastResolveMs < 5000) return;
  lastResolveMs = millis();
  skIp = MDNS.queryHost(SK_HOST, 2000);
  if (skIp == IPAddress(0, 0, 0, 0)) {
    Serial.printf("mDNS: %s.local not found, retrying\n", SK_HOST);
    return;
  }
  Serial.printf("mDNS: %s.local = %s\n", SK_HOST, skIp.toString().c_str());
  ws.begin(skIp.toString(), SK_PORT, "/signalk/v1/stream?subscribe=none");
  ws.onEvent(wsEvent);
  ws.setReconnectInterval(3000);
  wsBegun = true;
}

// ── Drawing ───────────────────────────────────────────────────────────
static LGFX_Sprite row(&lcd);                  // one table row, pushed whole → no flicker
static const int ROW_H = 20, TABLE_Y = 24;

static void fmtValue(const Item& it, char* buf, size_t n) {
  if (!it.lastMs) { snprintf(buf, n, "--"); return; }
  switch (it.kind) {
    case SPEED: snprintf(buf, n, "%.1f kn", it.value * 1.943844f); break;
    case DEPTH: snprintf(buf, n, "%.1f m", it.value); break;
    case ANGLE: {
      float d = fmodf(it.value * 57.29578f + 360.f, 360.f);
      snprintf(buf, n, "%03.0f\xB0", d); break;   // \xB0 → drawn as a circle (drawDeg)
    }
    case ANGLE_REL: {
      float d = it.value * 57.29578f;
      snprintf(buf, n, "%.0f\xB0 %c", fabsf(d), d < 0 ? 'P' : 'S'); break;
    }
    case POS:
      snprintf(buf, n, "%.3f%c %.3f%c", fabsf(it.lat), it.lat < 0 ? 'S' : 'N',
               fabsf(it.lon), it.lon < 0 ? 'W' : 'E');
      break;
  }
}

// Font2 has no degree glyph: draw text with each '\xB0' rendered as a small
// circle. right=true right-aligns the whole string at x.
static const int DEG_W = 6;
static void drawDeg(LGFX_Sprite& sp, const char* str, int x, int y, bool right) {
  int w = 0;
  for (const char* p = str; *p; p++) w += (*p == '\xB0') ? DEG_W : sp.textWidth(String(*p).c_str());
  int cx = right ? x - w : x;
  char seg[2] = {0, 0};
  for (const char* p = str; *p; p++) {
    if (*p == '\xB0') { sp.drawCircle(cx + 2, y + 4, 2, sp.getTextStyle().fore_rgb888); cx += DEG_W; continue; }
    seg[0] = *p;
    cx += sp.drawString(seg, cx, y);
  }
}

static void drawHeader() {
  row.fillScreen(TFT_NAVY);
  row.setTextColor(TFT_WHITE);
  char buf[64];
  if (WiFi.status() == WL_CONNECTED)
    snprintf(buf, sizeof(buf), "WiFi %ddBm", WiFi.RSSI());
  else
    snprintf(buf, sizeof(buf), "WiFi --");
  row.drawString(buf, 4, 2);
  snprintf(buf, sizeof(buf), "%s %s", SK_HOST, wsUp ? "connected" : (wsBegun ? "connecting" : "resolving"));
  row.setTextColor(wsUp ? TFT_GREENYELLOW : TFT_ORANGE);
  row.drawRightString(buf, 316, 2);
  row.pushSprite(0, 0);
}

static void drawRow(int i) {
  const Item& it = items[i];
  const uint32_t age = it.lastMs ? (millis() - it.lastMs) / 1000 : 0;
  const bool stale = !it.lastMs || age >= STALE_S;
  row.fillScreen(i % 2 ? 0x1082 : TFT_BLACK);
  row.setTextColor(TFT_CYAN);
  row.drawString(it.label, 4, 2);
  char buf[32];
  fmtValue(it, buf, sizeof(buf));
  row.setTextColor(stale ? TFT_DARKGREY : TFT_WHITE);
  if (it.kind == POS) row.drawString(buf, 40, 2);
  else                drawDeg(row, buf, 140, 2, true);
  row.setTextColor(TFT_LIGHTGREY);
  if (it.kind != POS) {
    snprintf(buf, sizeof(buf), "%.1f/s", it.rate);
    row.drawRightString(buf, 196, 2);
  }
  row.drawString(it.lastMs ? it.src : "", 204, 2);
  if (it.lastMs) {
    snprintf(buf, sizeof(buf), "%lus", (unsigned long)age);
    row.setTextColor(stale ? TFT_ORANGE : TFT_LIGHTGREY);
    row.drawRightString(buf, 316, 2);
  }
  row.pushSprite(0, TABLE_Y + i * ROW_H);
}

static void drawFooter() {
  row.fillScreen(TFT_BLACK);
  row.setTextColor(TFT_LIGHTGREY);
  char buf[64];
  snprintf(buf, sizeof(buf), "deltas %.1f/s   up %lus", msgRate, (unsigned long)(millis() / 1000));
  row.drawString(buf, 4, 2);
  if (WiFi.status() == WL_CONNECTED) row.drawRightString(WiFi.localIP().toString().c_str(), 316, 2);
  row.pushSprite(0, 240 - ROW_H);
}

static void updateLed() {
  if (WiFi.status() != WL_CONNECTED)            rgb(true, false, false);
  else if (!wsUp)                               rgb(false, false, true);
  else if (lastDataMs && millis() - lastDataMs < 5000) rgb(false, true, false);
  else                                          rgb(true, true, false);
}

// ── Arduino entry points ──────────────────────────────────────────────
void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nSailinGrace display — SignalK data flow");

  pinMode(AUDIO_EN, OUTPUT);  digitalWrite(AUDIO_EN, HIGH);   // amp off
  pinMode(RGB_R, OUTPUT); pinMode(RGB_G, OUTPUT); pinMode(RGB_B, OUTPUT);
  rgb(true, false, false);

  lcd.init();
  lcd.setRotation(1);                          // landscape, 320x240
  lcd.setBrightness(200);
  lcd.fillScreen(TFT_BLACK);
  row.setColorDepth(16);
  row.createSprite(320, ROW_H);
  row.setFont(&fonts::Font2);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("WiFi: joining %s\n", WIFI_SSID);
  MDNS.begin("sg-display");
}

void loop() {
  static bool wifiWasUp = false;
  const bool wifiUp = WiFi.status() == WL_CONNECTED;
  if (wifiUp != wifiWasUp) {
    wifiWasUp = wifiUp;
    if (wifiUp) Serial.printf("WiFi: connected, IP %s\n", WiFi.localIP().toString().c_str());
    else        Serial.println("WiFi: down");
  }

  ensureSignalK();
  if (wsBegun) ws.loop();

  const uint32_t now = millis();
  if (now - lastRateMs >= 2000) {              // rates over a 2 s window
    const float dt = (now - lastRateMs) / 1000.f;
    for (int i = 0; i < N_ITEMS; i++) { items[i].rate = items[i].count / dt; items[i].count = 0; }
    msgRate = msgCount / dt; msgCount = 0;
    lastRateMs = now;
  }

  static uint32_t lastDrawMs = 0;
  if (now - lastDrawMs >= 500) {
    lastDrawMs = now;
    drawHeader();
    for (int i = 0; i < N_ITEMS; i++) drawRow(i);
    drawFooter();
    updateLed();
  }
  delay(2);
}
