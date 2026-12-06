// SailinGrace bench instrument display.
//
// Joins WiFi, resolves the Pi (SK_HOST.local) over mDNS, opens the SignalK
// WebSocket with subscribe=none, then subscribes to the instrument paths it
// shows. Read-only: never writes to the server. Tap the screen to cycle:
//   Instruments — big-number tiles (STW, AWS, AWA, HDG, SOG, DPT) + COG/POS
//   SailinGrace — the app's live state (GET /api/state on the laptop, polled
//                 from a background task): polar %, recommended heading,
//                 expected VMG, true wind, current, sails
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
#include <HTTPClient.h>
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
static uint32_t wsDownSinceMs = 0;  // socket begun but not up since then; 0 = up
static IPAddress skIp;
static volatile bool skResolved = false;   // sgTask sets it once skIp is valid; loop() clears it to ask for a fresh lookup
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

// ── SailinGrace state (polled by sgTask on core 0) ───────────────────
struct SgState {
  float    polar, recHdg, hdg, expVmg, expAwa, tws, twa, curKt, curSet;  // NAN = null
  char     sail[12], sailUp[12], helm[16];
  uint32_t lastMs;              // last good poll; 0 = never
};
static SgState sg = {NAN, NAN, NAN, NAN, NAN, NAN, NAN, NAN, NAN};
static portMUX_TYPE sgMux = portMUX_INITIALIZER_UNLOCKED;
static IPAddress sgIp;
static volatile bool sgResolved = false;
static volatile int  sgHttp = 0;    // last HTTP code (<0 = connect error)

static float jf(JsonVariant v) { return v.is<float>() ? v.as<float>() : NAN; }

// Background task: owns every mDNS lookup (the Pi's and the laptop's), so two
// queries never overlap and the screen never waits on one; then polls the app.
static void sgTask(void*) {
  int sgFails = 0;                  // connect errors in a row
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(SG_POLL_MS));
    if (WiFi.status() != WL_CONNECTED) continue;
    if (!skResolved) {
      IPAddress ip = MDNS.queryHost(SK_HOST, 2000);
      if (ip == IPAddress()) {
        Serial.printf("mDNS: %s.local not found, retrying\n", SK_HOST);
      } else {
        skIp = ip;
        skResolved = true;
        Serial.printf("mDNS: %s.local = %s\n", SK_HOST, ip.toString().c_str());
      }
    }
    if (!sgResolved) {
      IPAddress ip = MDNS.queryHost(SG_HOST, 2000);
      if (ip == IPAddress()) continue;
      sgIp = ip;
      sgResolved = true;
      sgFails = 0;
      Serial.printf("mDNS: %s.local = %s\n", SG_HOST, ip.toString().c_str());
    }
    HTTPClient http;
    http.setConnectTimeout(800);
    http.setTimeout(800);
    http.begin(sgIp.toString(), SG_PORT, "/api/state");
    const int code = http.GET();
    if (code != sgHttp) Serial.printf("SailinGrace: HTTP %d\n", code);
    sgHttp = code;
    // The laptop may have a new address: look it up again after a run of failures.
    if (code >= 0) sgFails = 0;
    else if (++sgFails >= SG_RELOOKUP_FAILS) {
      Serial.printf("SailinGrace: no answer %d times, looking up %s.local again\n", sgFails, SG_HOST);
      sgResolved = false;
    }
    if (code == 200) {
      JsonDocument doc;
      if (!deserializeJson(doc, http.getStream())) {
        SgState s;
        s.polar  = jf(doc["polar_pct"]);
        s.recHdg = jf(doc["rec_heading_deg"]);
        s.hdg    = jf(doc["hdg_deg"]);
        s.expVmg = jf(doc["expected_vmg_kt"]);
        s.expAwa = jf(doc["expected_awa_deg"]);
        s.tws    = jf(doc["tws_kt"]);
        s.twa    = jf(doc["twa_deg"]);
        s.curKt  = jf(doc["current_speed_kt"]);
        s.curSet = jf(doc["current_set_deg"]);
        strlcpy(s.sail,   doc["sail"]    | "--", sizeof(s.sail));
        strlcpy(s.sailUp, doc["sail_up"] | "--", sizeof(s.sailUp));
        strlcpy(s.helm,   doc["helm"]    | "--", sizeof(s.helm));
        s.lastMs = millis();
        portENTER_CRITICAL(&sgMux);
        sg = s;
        portEXIT_CRITICAL(&sgMux);
      }
    }
    http.end();
  }
}

static SgState sgSnapshot() {
  portENTER_CRITICAL(&sgMux);
  SgState s = sg;
  portEXIT_CRITICAL(&sgMux);
  return s;
}

static bool sgStale(const SgState& s) {
  return !s.lastMs || (millis() - s.lastMs) / 1000 >= STALE_S;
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

// Start the socket once sgTask has resolved SK_HOST. The heartbeat drops a
// connection the Pi stopped answering on (power or WiFi lost without a close),
// so the library reconnects and resubscribes. If the stream stays down for
// SK_RELOOKUP_MS, the Pi may have a new address: drop the socket and look it
// up again.
static void ensureSignalK() {
  if (WiFi.status() != WL_CONNECTED) return;
  const uint32_t now = millis();
  if (wsBegun) {
    if (wsUp) { wsDownSinceMs = 0; return; }
    if (!wsDownSinceMs) wsDownSinceMs = now;
    if (now - wsDownSinceMs < SK_RELOOKUP_MS) return;
    Serial.printf("SignalK: no stream for %lus, looking up %s.local again\n",
                  (unsigned long)(SK_RELOOKUP_MS / 1000), SK_HOST);
    ws.disconnect();
    wsBegun = false;
    skResolved = false;
    return;
  }
  if (!skResolved) return;
  ws.begin(skIp.toString(), SK_PORT, "/signalk/v1/stream?subscribe=none");
  ws.onEvent(wsEvent);
  ws.setReconnectInterval(SK_RECONNECT_MS);
  ws.enableHeartbeat(SK_PING_MS, SK_PONG_MS, 2);
  wsBegun = true;
  wsDownSinceMs = now;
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

enum Page : uint8_t { PAGE_INSTR, PAGE_SG, PAGE_FLOW, PAGE_STATUS, N_PAGES };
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
// Markers: the live AWA arrow (filled, points in); SailinGrace's expected AWA
// (yellow outline, points in) and recommended heading relative to the bow
// (white, points out).
struct Marker { int p[6]; uint16_t color; bool hollow; };
static Marker shown[3];
static int nShown = 0;

static const int TILE_W = 99, TILE_H = 89, TILE_Y = RING_T + RING;
// items[] indices: STW, AWS, AWA, HDG, SOG, DPT
static const int TILE_ITEMS[6] = {0, 1, 2, 5, 6, 8};

static void pushTile(int slot, const char* label, const char* unit, uint16_t unitColor,
                     const char* num, bool stale) {
  tile.fillScreen(0x18E3);
  tile.setFont(&fonts::Font2);
  tile.setTextDatum(top_left);
  tile.setTextColor(TFT_CYAN);
  tile.drawString(label, 5, 4);
  tile.setTextColor(stale ? TFT_DARKGREY : unitColor);
  drawDeg(tile, unit, TILE_W - 5, 4, true);
  tile.setFont(&fonts::FreeSansBold24pt7b);
  tile.setTextDatum(middle_center);
  tile.setTextColor(stale ? TFT_DARKGREY : TFT_WHITE);
  if (tile.textWidth(num) > TILE_W - 4) tile.setFont(&fonts::FreeSansBold18pt7b);
  tile.drawString(num, TILE_W / 2, TILE_H / 2 + 8);
  tile.pushSprite(RING + (slot % 3) * (TILE_W + 1), TILE_Y + (slot / 3) * (TILE_H + 1));
}

static void drawTile(int slot) {
  const Item& it = items[TILE_ITEMS[slot]];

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
  pushTile(slot, it.label, unit, unitColor, num, isStale(it));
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
    nShown = 0;
  }
  const float step = 5.f / 57.29578f;         // snap to 5°
  Marker m[3];
  memset(m, 0, sizeof(m));                    // padding too: shown[] is memcmp'd
  int n = 0;
  auto add = [&](float a, bool in, uint16_t color, bool hollow) {
    a = roundf(a / step) * step;
    Marker& k = m[n++];
    ringPoint(a, in ? RING - 1 : 0, k.p[0], k.p[1]);           // tip
    ringPoint(a - 0.09f, in ? 0 : RING - 1, k.p[2], k.p[3]);   // base, ±5°
    ringPoint(a + 0.09f, in ? 0 : RING - 1, k.p[4], k.p[5]);
    k.color = color;
    k.hollow = hollow;
  };
  const Item& awa = items[2];                 // SignalK: + starboard, − port
  if (awa.lastMs)
    add(awa.value, true, isStale(awa) ? TFT_DARKGREY : (awa.value < 0 ? TFT_RED : TFT_GREEN), false);
  const SgState s = sgSnapshot();
  if (!sgStale(s)) {
    if (!isnan(s.recHdg) && !isnan(s.hdg)) add((s.recHdg - s.hdg) / 57.29578f, false, TFT_WHITE, false);
    if (!isnan(s.expAwa)) add(s.expAwa / 57.29578f, true, TFT_YELLOW, true);
  }
  if (n == nShown && !memcmp(m, shown, n * sizeof(Marker))) return;
  for (int i = 0; i < nShown; i++) {
    const int* p = shown[i].p;
    lcd.fillTriangle(p[0], p[1], p[2], p[3], p[4], p[5], RING_BG);
  }
  if (nShown) drawRingTicks();
  for (int i = 0; i < n; i++) {
    const int* p = m[i].p;
    if (m[i].hollow) lcd.drawTriangle(p[0], p[1], p[2], p[3], p[4], p[5], m[i].color);
    else             lcd.fillTriangle(p[0], p[1], p[2], p[3], p[4], p[5], m[i].color);
  }
  memcpy(shown, m, sizeof(m));
  nShown = n;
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

// ── SailinGrace page ─────────────────────────────────────────────────
static void fmtNum(char* buf, size_t n, const char* fmt, float v) {
  if (isnan(v)) snprintf(buf, n, "--"); else snprintf(buf, n, fmt, v);
}

static void drawSailinGrace() {
  const SgState s = sgSnapshot();
  const bool stale = sgStale(s);
  char num[16], unit[16];

  fmtNum(num, sizeof(num), "%.0f", s.polar);
  pushTile(0, "POLAR", "%", TFT_LIGHTGREY, num, stale);

  fmtNum(num, sizeof(num), "%03.0f", isnan(s.recHdg) ? NAN : fmodf(s.recHdg + 360.f, 360.f));
  uint16_t c = TFT_LIGHTGREY;
  strcpy(unit, "\xB0");
  if (!isnan(s.recHdg) && !isnan(s.hdg)) {    // steer cue: how far, which way
    const float d = fmodf(s.recHdg - s.hdg + 540.f, 360.f) - 180.f;
    snprintf(unit, sizeof(unit), d < 0 ? "<%.0f\xB0" : "%.0f\xB0>", fabsf(d));
    c = d < 0 ? TFT_RED : TFT_GREEN;
  }
  pushTile(1, "REC", unit, c, num, stale);

  fmtNum(num, sizeof(num), "%.1f", s.expVmg);
  pushTile(2, "VMG", "kn", TFT_LIGHTGREY, num, stale);

  fmtNum(num, sizeof(num), "%.1f", s.tws);
  pushTile(3, "TWS", "kn", TFT_LIGHTGREY, num, stale);

  fmtNum(num, sizeof(num), "%.0f", isnan(s.twa) ? NAN : fabsf(s.twa));
  c = TFT_LIGHTGREY;
  strcpy(unit, "\xB0");
  if (!isnan(s.twa)) { strcpy(unit, s.twa < 0 ? "\xB0 P" : "\xB0 S"); c = s.twa < 0 ? TFT_RED : TFT_GREEN; }
  pushTile(4, "TWA", unit, c, num, stale);

  fmtNum(num, sizeof(num), "%.1f", s.curKt);
  fmtNum(unit, sizeof(unit), "%03.0f\xB0", s.curSet);
  pushTile(5, "CUR", unit, TFT_LIGHTGREY, num, stale);

  drawWindRing();

  row.fillScreen(TFT_BLACK);
  row.setTextColor(TFT_CYAN);
  row.drawString("SAIL", 4, 2);
  row.drawString("UP", 120, 2);
  row.drawString("HELM", 210, 2);
  row.setTextColor(stale ? TFT_DARKGREY : TFT_WHITE);
  row.drawString(s.sail, 40, 2);
  row.drawString(s.sailUp, 142, 2);
  row.drawString(s.helm, 248, 2);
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
  const SgState sgs = sgSnapshot();
  if (!sgResolved) snprintf(buf, sizeof(buf), "%s.local  resolving", SG_HOST);
  else if (sgs.lastMs) snprintf(buf, sizeof(buf), "%s:%d  HTTP %d  %lus ago", sgIp.toString().c_str(), SG_PORT,
                                (int)sgHttp, (unsigned long)((millis() - sgs.lastMs) / 1000));
  else snprintf(buf, sizeof(buf), "%s:%d  HTTP %d", sgIp.toString().c_str(), SG_PORT, (int)sgHttp);
  statusLine(8, "Grace", buf, sgStale(sgs) ? TFT_ORANGE : TFT_WHITE);
  row.fillScreen(TFT_BLACK);
  row.setTextColor(TFT_DARKGREY);
  row.drawCenterString("tap to change page", 160, 2);
  row.pushSprite(0, 240 - ROW_H);
}

static void drawPage() {
  drawHeader();
  switch (page) {
    case PAGE_INSTR:  drawInstruments(); break;
    case PAGE_SG:     drawSailinGrace(); break;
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
  xTaskCreatePinnedToCore(sgTask, "sg", 8192, nullptr, 1, nullptr, 0);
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
