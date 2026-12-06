// SailinGrace bench instrument display.
//
// Joins WiFi, resolves the Pi (SK_HOST.local) over mDNS, opens the SignalK
// WebSocket with subscribe=none, then subscribes to the instrument paths it
// shows. Read-only: never writes to the server. Tap the screen to cycle:
//   Instruments — big-number tiles (STW, AWS, AWA, HDG, SOG, DPT) + COG/POS
//   Data flow   — per path: value, update rate, $source, age
//   Status      — WiFi, server, stream, heap, uptime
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

static bool isStale(const Item& it) {
  return !it.lastMs || (millis() - it.lastMs) / 1000 >= STALE_S;
}

// True wind (water-referenced) from STW/AWS/AWA; the Pi doesn't compute it.
// A fresh server value wins over ours.
static void calcTrueWind(uint32_t now) {
  const Item &stw = items[0], &aws = items[1], &awa = items[2];
  if (isStale(stw) || isStale(aws) || isStale(awa)) return;
  const float x = aws.value * cosf(awa.value) - stw.value;
  const float y = aws.value * sinf(awa.value);
  const float tw[2] = {hypotf(x, y), atan2f(y, x)};
  for (int i = 0; i < 2; i++) {
    Item& it = items[3 + i];
    if (!isStale(it) && strcmp(it.src, "calc") != 0) continue;
    it.value = tw[i];
    strcpy(it.src, "calc");
    it.lastMs = now;
    it.count++;
  }
}

static void handleDelta(uint8_t* payload, size_t len) {
  JsonDocument doc;
  if (deserializeJson(doc, payload, len)) return;
  JsonArray updates = doc["updates"];
  if (updates.isNull()) return;                // hello message, etc.
  msgCount++;
  const uint32_t now = millis();
  bool windIn = false;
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
      if (it <= &items[2]) windIn = true;     // STW, AWS or AWA
    }
  }
  if (windIn) calcTrueWind(now);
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

enum Page : uint8_t { PAGE_INSTR, PAGE_FLOW, PAGE_STATUS, N_PAGES };
static uint8_t page = PAGE_INSTR;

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
  for (int i = 0; i < N_PAGES; i++) {          // page dots
    const int cx = 128 + i * 10;
    if (i == page) row.fillCircle(cx, 10, 3, TFT_WHITE);
    else           row.drawCircle(cx, 10, 3, TFT_LIGHTGREY);
  }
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

// ── Instruments page ──────────────────────────────────────────────────
static LGFX_Sprite tile(&lcd);
// Wind ring: a band around the tiles. An arrow on it sits where the apparent
// wind comes from (bow = top centre) and points in: green starboard, red port.
static const int RING = 10;                   // band thickness
static const int RING_T = 20, RING_B = 220;   // between header and bottom strip
static const uint16_t RING_BG = 0x0841;
static bool ringDirty = true;                 // band needs a full repaint
static bool arrowShown = false;
static int arrowPts[6];
static uint16_t arrowColor;

static const int TILE_W = 99, TILE_H = 89, TILE_Y = RING_T + RING;
// items[] indices: STW, AWS, AWA, HDG, SOG, DPT
static const int TILE_ITEMS[6] = {0, 1, 2, 5, 6, 8};

static void drawTile(int slot) {
  const Item& it = items[TILE_ITEMS[slot]];
  const bool stale = isStale(it);
  tile.fillScreen(0x18E3);
  tile.setFont(&fonts::Font2);
  tile.setTextDatum(top_left);
  tile.setTextColor(TFT_CYAN);
  tile.drawString(it.label, 5, 4);

  char unit[8] = "";
  uint16_t unitColor = TFT_LIGHTGREY;
  char num[16];
  float d = it.value * 57.29578f;
  switch (it.kind) {
    case SPEED:     snprintf(num, sizeof(num), "%.1f", it.value * 1.943844f); strcpy(unit, "kn"); break;
    case DEPTH:     snprintf(num, sizeof(num), "%.1f", it.value); strcpy(unit, "m"); break;
    case ANGLE:     snprintf(num, sizeof(num), "%03.0f", fmodf(d + 360.f, 360.f)); strcpy(unit, "\xB0M"); break;
    case ANGLE_REL:
      snprintf(num, sizeof(num), "%.0f", fabsf(d));
      strcpy(unit, d < 0 ? "\xB0 P" : "\xB0 S");
      unitColor = d < 0 ? TFT_RED : TFT_GREEN;   // port red, starboard green
      break;
    default:        num[0] = '\0'; break;
  }
  if (!it.lastMs) strcpy(num, "--");
  tile.setTextColor(stale ? TFT_DARKGREY : unitColor);
  drawDeg(tile, unit, TILE_W - 5, 4, true);

  tile.setFont(&fonts::FreeSansBold24pt7b);
  tile.setTextDatum(middle_center);
  tile.setTextColor(stale ? TFT_DARKGREY : TFT_WHITE);
  if (tile.textWidth(num) > TILE_W - 4) tile.setFont(&fonts::FreeSansBold18pt7b);
  tile.drawString(num, TILE_W / 2, TILE_H / 2 + 8);
  tile.pushSprite(RING + (slot % 3) * (TILE_W + 1), TILE_Y + (slot / 3) * (TILE_H + 1));
}

// Where a ray from the ring centre at angle a (radians, clockwise from the
// bow) meets the rectangle inset by `inset` from the ring's outer edge.
static void ringPoint(float a, int inset, int& x, int& y) {
  const float s = sinf(a), c = cosf(a);
  const float cy = (RING_T + RING_B) / 2.f;
  const float hw = 160.f - inset, hh = (RING_B - RING_T) / 2.f - inset;
  float t = 1e9f;
  if (fabsf(s) > 1e-3f) t = hw / fabsf(s);
  if (fabsf(c) > 1e-3f) t = fminf(t, hh / fabsf(c));
  x = lroundf(160.f + s * t);
  y = lroundf(cy - c * t);
}

static void drawRingTicks() {                 // every 30°, longer at the bow
  for (int d = 0; d < 360; d += 30) {
    int x0, y0, x1, y1;
    ringPoint(d / 57.29578f, 0, x0, y0);
    ringPoint(d / 57.29578f, d == 0 ? RING : 3, x1, y1);
    lcd.drawLine(x0, y0, x1, y1, TFT_LIGHTGREY);
  }
}

static void drawWindRing() {
  if (ringDirty) {
    lcd.fillRect(0, RING_T, 320, RING, RING_BG);
    lcd.fillRect(0, RING_B - RING, 320, RING, RING_BG);
    lcd.fillRect(0, RING_T, RING, RING_B - RING_T, RING_BG);
    lcd.fillRect(320 - RING, RING_T, RING, RING_B - RING_T, RING_BG);
    drawRingTicks();
    ringDirty = false;
    arrowShown = false;
  }
  const Item& awa = items[2];
  int p[6];
  uint16_t color = 0;
  if (awa.lastMs) {
    const float step = 5.f / 57.29578f;       // snap to 5°
    const float a = roundf(awa.value / step) * step;   // SignalK: + starboard, − port
    ringPoint(a, RING - 1, p[0], p[1]);       // tip, pointing in
    ringPoint(a - 0.09f, 0, p[2], p[3]);      // base on the outer edge, ±5°
    ringPoint(a + 0.09f, 0, p[4], p[5]);
    color = isStale(awa) ? TFT_DARKGREY : (a < 0 ? TFT_RED : TFT_GREEN);
  }
  if (arrowShown && awa.lastMs && color == arrowColor && !memcmp(p, arrowPts, sizeof(p))) return;
  if (arrowShown) {
    lcd.fillTriangle(arrowPts[0], arrowPts[1], arrowPts[2], arrowPts[3], arrowPts[4], arrowPts[5], RING_BG);
    drawRingTicks();
    arrowShown = false;
  }
  if (!awa.lastMs) return;
  lcd.fillTriangle(p[0], p[1], p[2], p[3], p[4], p[5], color);
  memcpy(arrowPts, p, sizeof(p));
  arrowColor = color;
  arrowShown = true;
}

static void drawInstruments() {
  for (int i = 0; i < 6; i++) drawTile(i);
  drawWindRing();
  // Bottom strip: COG and position
  const Item& cog = items[7];
  const Item& pos = items[9];
  char buf[48];
  row.fillScreen(TFT_BLACK);
  row.setTextColor(TFT_CYAN);
  row.drawString("COG", 4, 2);
  if (cog.lastMs) snprintf(buf, sizeof(buf), "%03.0f\xB0", fmodf(cog.value * 57.29578f + 360.f, 360.f));
  else            strcpy(buf, "--");
  row.setTextColor(isStale(cog) ? TFT_DARKGREY : TFT_WHITE);
  drawDeg(row, buf, 40, 2, false);
  row.setTextColor(TFT_CYAN);
  row.drawString("POS", 104, 2);
  fmtValue(pos, buf, sizeof(buf));
  row.setTextColor(isStale(pos) ? TFT_DARKGREY : TFT_WHITE);
  row.drawString(buf, 140, 2);
  row.pushSprite(0, 240 - ROW_H);
}

// ── Status page ───────────────────────────────────────────────────────
static void statusLine(int i, const char* label, const char* value, uint16_t color = TFT_WHITE) {
  row.fillScreen(i % 2 ? 0x1082 : TFT_BLACK);
  row.setTextColor(TFT_CYAN);
  row.drawString(label, 4, 2);
  row.setTextColor(color);
  row.drawString(value, 80, 2);
  row.pushSprite(0, TABLE_Y + i * ROW_H);
}

static void drawStatus() {
  char buf[64];
  const bool wifiUp = WiFi.status() == WL_CONNECTED;
  snprintf(buf, sizeof(buf), "%s  %d dBm", WIFI_SSID, wifiUp ? WiFi.RSSI() : 0);
  statusLine(0, "WiFi", wifiUp ? buf : "not connected", wifiUp ? TFT_WHITE : TFT_ORANGE);
  statusLine(1, "IP", wifiUp ? WiFi.localIP().toString().c_str() : "--");
  snprintf(buf, sizeof(buf), "%s.local  %s:%d", SK_HOST, wsBegun ? skIp.toString().c_str() : "?", SK_PORT);
  statusLine(2, "Server", buf);
  statusLine(3, "Stream", wsUp ? "connected" : (wsBegun ? "connecting" : "resolving"),
             wsUp ? TFT_GREENYELLOW : TFT_ORANGE);
  snprintf(buf, sizeof(buf), "%.1f/s", msgRate);
  statusLine(4, "Deltas", buf);
  int live = 0;
  for (int i = 0; i < N_ITEMS; i++) if (!isStale(items[i])) live++;
  snprintf(buf, sizeof(buf), "%d of %d live", live, N_ITEMS);
  statusLine(5, "Paths", buf);
  snprintf(buf, sizeof(buf), "free %u KB  (min %u KB)",
           (unsigned)(ESP.getFreeHeap() / 1024), (unsigned)(ESP.getMinFreeHeap() / 1024));
  statusLine(6, "Heap", buf);
  const uint32_t up = millis() / 1000;
  snprintf(buf, sizeof(buf), "%luh %02lum %02lus", (unsigned long)(up / 3600),
           (unsigned long)(up / 60 % 60), (unsigned long)(up % 60));
  statusLine(7, "Uptime", buf);
  row.fillScreen(TFT_BLACK);
  row.setTextColor(TFT_DARKGREY);
  row.drawCenterString("tap to change page", 160, 2);
  row.pushSprite(0, 240 - ROW_H);
}

static void drawPage() {
  drawHeader();
  switch (page) {
    case PAGE_INSTR:  drawInstruments(); break;
    case PAGE_FLOW:
      for (int i = 0; i < N_ITEMS; i++) drawRow(i);
      drawFooter();
      break;
    case PAGE_STATUS: drawStatus(); break;
  }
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
  Serial.println("\nSailinGrace display");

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
  tile.setColorDepth(16);
  tile.createSprite(TILE_W, TILE_H);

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

  // Tap (press edge, debounced) → next page.
  static bool wasTouched = false;
  static uint32_t lastTapMs = 0, lastDrawMs = 0;
  int32_t tx, ty;
  const bool touched = lcd.getTouch(&tx, &ty);
  if (touched && !wasTouched && now - lastTapMs > 300) {
    lastTapMs = now;
    page = (page + 1) % N_PAGES;
    lcd.fillScreen(TFT_BLACK);
    ringDirty = true;
    lastDrawMs = 0;                            // redraw now
  }
  wasTouched = touched;

  if (now - lastDrawMs >= 500) {
    lastDrawMs = now;
    drawPage();
    updateLed();
  }
  delay(2);
}
