# Bench instrument display

**Last Updated**: 2026-12-06

Firmware in [`../firmware-display/`](../firmware-display/) for an
ESP32-2432S028 ("Cheap Yellow Display"). It shows live SignalK data from
the Pi's signalk-server on a 2.8" touchscreen.

**This is a bench and demo device only.** It runs indoors on house power and
is never connected to a boat bus. It is read-only to SignalK and never writes
to the server. It is separate from the race logger in
[`../firmware/`](../firmware/).

## Hardware

ESP32-2432S028: 2.8" ILI9341 (320x240, landscape), XPT2046 resistive touch,
RGB LED, microSD slot (unused), CH340 USB. Pins are in
[`config.h`](../firmware-display/src/config.h) and match this board revision
(audio enable on GPIO4, RGB red on GPIO22).

| Function | Pins |
|---|---|
| Display (HSPI) | SCK 14, MOSI 13, MISO 12, CS 15, DC 2, no RST. Backlight 21, active HIGH |
| Touch (VSPI) | SCK 25, MOSI 32, MISO 39, CS 33, IRQ 36. 39 and 36 are input-only |
| RGB LED | R 22, G 16, B 17, active LOW |
| Speaker amp enable | GPIO4, active LOW, held HIGH (off) |

The display and touch use separate SPI buses. Don't rely on the touch IRQ
alone; the firmware polls `getTouch()`.

**Touch calibration** is set in the `LGFX` class in `main.cpp`, not in
`config.h`. The raw ADC range was measured by pressing the corners of this
board: `x_min = 300, x_max = 3900, y_min = 3800, y_max = 200`.

**Mirrored-Y gotcha:** in landscape the raw touch Y axis runs right to left.
To un-mirror it, `y_min` is set *greater* than `y_max`. If taps land on the
wrong side of the screen, check this before changing the rotation.

## Build and flash

```bash
cp firmware-display/src/secrets_template.h firmware-display/src/secrets.h
# edit WIFI_SSID / WIFI_PASSWORD (house WiFi)
cd firmware-display && pio run -t upload --upload-port /dev/ttyUSB1
pio device monitor -b 115200     # optional: serial log
```

`secrets.h` is gitignored (`firmware-display/src/secrets.h` in
[`.gitignore`](../.gitignore)), so don't commit it. The upload speed is 921600.
If uploads are flaky, drop it to 460800 in `platformio.ini`. Libraries are
pinned in [`platformio.ini`](../firmware-display/platformio.ini): LovyanGFX,
WebSockets and ArduinoJson.

## Data path

1. Joins house WiFi in STA mode and advertises itself over mDNS as `sg-display`.
2. Resolves `trainapi4.local` over mDNS (`SK_HOST`) from a background task,
   retrying until it gets an answer. The same task resolves the laptop, so the
   screen never waits on a lookup and the SailinGrace page works without the
   Pi.
3. Opens `ws://<ip>:3000/signalk/v1/stream?subscribe=none` and reconnects
   every 5 s if the connection drops. A heartbeat ping every 15 s drops a
   connection the Pi has stopped answering (power or WiFi lost without a
   close) after two missed pongs, so the display reconnects instead of
   showing frozen values as "connected". If the stream stays down for 30 s,
   the display looks the Pi up again in case it has a new address. Each
   reconnect attempt to an unreachable Pi stalls the screen for up to 1 s
   (`WEBSOCKETS_TCP_TIMEOUT`).
4. On connect, sends one subscribe message for context `vessels.self` with
   `policy: instant` and `minPeriod: 200` ms for each of these paths:

| Label | Path |
|---|---|
| STW | `navigation.speedThroughWater` |
| AWS | `environment.wind.speedApparent` |
| AWA | `environment.wind.angleApparent` |
| TWS | `environment.wind.speedTrue` |
| TWA | `environment.wind.angleTrueWater` |
| HDG | `navigation.headingMagnetic` |
| SOG | `navigation.speedOverGround` |
| COG | `navigation.courseOverGroundTrue` |
| DPT | `environment.depth.belowTransducer` |
| POS | `navigation.position` |

The Pi doesn't compute true wind, so the display does: TWS/TWA come from the
water-referenced triangle on STW, AWS and AWA (x = AWS·cos AWA − STW,
y = AWS·sin AWA), recomputed on each delta that touches one of them while all
three are fresh. Source shows as `calc`. A fresh server value takes precedence.

Speeds are shown in knots, depth in metres and angles in degrees. A value
turns grey (stale) when it hasn't updated for 5 s (`STALE_S`). Rates are
averaged over 2 s, and the screen redraws every 500 ms.

## Pages

Tap anywhere to cycle through the pages (debounced to 300 ms). The dots in
the header show which page is open.

- **Instruments:** a 3x2 grid of tiles for STW, AWS, AWA, HDG (°M), SOG and
  DPT, with a COG/POS strip along the bottom. A ring around the tiles shows an
  apparent wind arrow at the AWA bearing (bow at top centre). The arrow points
  inward, snaps to 5°, and is green for starboard, red for port, and grey when
  stale. The AWA tile uses the same colours for its S/P suffix. When the
  SailinGrace app is answering, the ring also shows its expected AWA and
  recommended heading, as on the SailinGrace page.
- **SailinGrace:** the app's own outputs, from `GET /api/state` on the laptop
  (`SG_HOST.local:SG_PORT`, default `TrainAThought.local:8100`), polled once a
  second from a background task so a slow or missing app never stalls the
  screen. Tiles: polar %, recommended heading (corner shows the turn, `<12°`
  red to port, `12°>` green to starboard), expected VMG, TWS, TWA, current
  (drift, set); strip: recommended sail, sail up, helm. The wind ring adds
  SailinGrace's expected AWA (yellow outline, points in) and the recommended
  heading relative to the bow (white, points out). Fields the app returns as
  null show `--`; recommended heading, expected VMG/AWA need an active route.
  The app must listen on the LAN (`uvicorn ... --host 0.0.0.0`), which exposes
  its whole API to that network. After 5 failed polls in a row the display
  looks the laptop up again, in case its address changed.
- **Data flow:** one row per subscribed path showing the value, update rate,
  `$source` and age. A footer shows the overall delta rate, uptime and IP.
- **Status:** WiFi SSID/RSSI, IP, server (`trainapi4.local` IP:port), stream
  state, delta rate, live path count, heap (free and minimum) and uptime,
  plus the SailinGrace feed (address, last HTTP code, age).

## LED

| Colour | Meaning |
|---|---|
| Red | No WiFi |
| Blue | WiFi up, SignalK not connected |
| Green | Data flowing (a subscribed path updated in the last 5 s) |
| Yellow | SignalK connected, but no data in 5 s |

## Not yet

- ⏳ SD logging — backlog, low priority. The same data is already logged
  twice: the race logger (`firmware/`) writes NDJSON to SD, and the Pi's
  delta logger records everything signalk-server sees. Worth doing only if
  the display needs to record something neither has (e.g. SailinGrace
  outputs). The SD slot's pins on this board are unverified (the usual
  layout is CS 5, SCK 18, MISO 19, MOSI 23).
- ⏳ True wind disagrees between pages. The display's own TWS/TWA (Data
  flow) is the instant triangle; SailinGrace's (SailinGrace page) is
  filter-smoothed, and lags the simulator's step changes badly (2026-12-12:
  AWA −30°, AWS 20, STW 6.5 → display 14.7 kn / 43° P, app 8.6 kn / 3° S).
  Not yet investigated on the app side.
- ⏳ Pi as a WiFi access point. For now the display joins the house WiFi.
