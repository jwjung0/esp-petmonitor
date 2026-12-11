# esp-petmonitor

ESP32-S3 pet camera firmware: **OV3660** HD MJPEG + selectable 24 GHz mmWave radar (**HLK-LD1125H** default, or **HLK-LD2410C**). Wi‑Fi STA credentials live in NVS (set over USB serial). Local radar setup UI at **`/web`** with a titlebar device selector. FastAPI radar ingest is deferred. PlatformIO + Arduino framework; board setup matches `esp-autoDriving` (N16R8 OPI PSRAM).

## Hardware

| Part                 | Role                                      |
| -------------------- | ----------------------------------------- |
| ESP32-S3-N16R8 CAM   | MCU + Wi‑Fi (STA) + camera FPC            |
| OV3660 (120deg 75MM) | Camera module (board connector)           |
| HLK-LD1125H          | 24 GHz presence radar (mov/occ + distance)|
| HLK-LD2410C          | Alternate: gate energy / sensitivity      |
| MAX98357A            | I2S class-D speaker amp                   |
| 1609 8 Ω 1 W         | Speaker                                   |

### BOM (KRW)

| Part               | Qty | Price      |
| ------------------ | --- | ---------- |
| ESP32-S3 N16R8 CAM | 1   | 6,150      |
| OV3660             | 1   | 7,900      |
| HLK-LD1125H        | 1   | (update)   |
| HLK-LD2410C        | 1   | 6,300      |
| MAX98357A          | 1   | 1,350      |
| 1609 8 Ω 1 W       | 1   | 410        |
| **Total**          |     | **22,110** |

curl -sS -m 5 -D - -o /dev/null \
 "http://192.168.45.131:8120/stream?access_token=PASTE_TOKEN"

### Camera pins (board FPC)

Standard ESP32-S3-N16R8 CAM map:

| Signal       | GPIO                         |
| ------------ | ---------------------------- |
| D0–D7        | 11, 9, 8, 10, 12, 18, 17, 16 |
| XCLK / PCLK  | 15 / 13                      |
| VSYNC / HREF | 6 / 7                        |
| SIOD / SIOC  | 4 / 5                        |
| PWDN / RESET | unused (-1)                  |

Do **not** use GPIO **35 / 36 / 37** (PSRAM), **19 / 20** (USB), or camera pins above for other peripherals.

### Radar wiring

Both modules share the same pins (swap the hardware when changing type in `/web`):

| Radar TX/RX | ESP32-S3                  |
| ----------- | ------------------------- |
| VCC         | 5V / VIN                  |
| GND         | GND                       |
| TX (UT)     | **GPIO39** (ESP RX) |
| RX (UR)     | **GPIO38** (ESP TX) |

| Module     | UART baud |
| ---------- | --------- |
| LD1125H    | **115200** 8N1 |
| LD2410C    | **256000** 8N1 |

Mount the module a few cm from the Wi‑Fi antenna to reduce false triggers. Do **not** use GPIO48 for UART — it is the onboard WS2812 (bright white when driven). Baud is set automatically when you switch device type.

### Speaker wiring (MAX98357A)

Power the amp from **3V3**. At 5 V it can deliver about **1.8 W** into 8 Ω and will overdrive this 1 W speaker. Leave **GAIN** open (**9 dB**). Do not tie GAIN to GND (12 dB) or through 100 kΩ to GND (15 dB).

| MAX98357A | ESP32-S3 / speaker                                  |
| --------- | --------------------------------------------------- |
| VIN       | **3V3**                                             |
| GND       | GND                                                 |
| BCLK      | **GPIO1**                                           |
| LRC       | **GPIO42**                                          |
| DIN       | **GPIO41**                                          |
| SD        | **GPIO2** (high = on, left channel; low = shutdown) |
| GAIN      | open                                                |
| OUT+      | speaker +                                           |
| OUT−      | speaker −                                           |

These four sit together on the right header, just below RX: **1, 2, 42, 41**. Next on that rail: **40, 39, 38**. GPIO14 is the other rail. Class-D bridge: do **not** ground either speaker lead. The module pulldown holds SD in shutdown until GPIO2 is driven high; that pin also drives the onboard LED, so the LED stays on while a clip is playing. GPIO41/42 are JTAG MTDI/MTMS; USB-JTAG on GPIO19/20 is unchanged.

### Stop button (cancel play)

Push switch on the same right header as the amp:

| Signal     | Wiring                      |
| ---------- | --------------------------- |
| **GPIO40** | one side of the push switch |
| **GND**    | other side                  |

Internal pull-up (`INPUT_PULLUP`); no external resistor. **Press** interrupts and permanently cancels the current `/sound.mp3` session (amp off, play task ends). **Release does not resume** — start again with `play` or `POST /api/play`. Do not use GPIO **35 / 36 / 37** (PSRAM).

### Sound file

One clip, on the existing flash FS partition (3.4 MB LittleFS, separate from the firmware):

```
data/sound.mp3
```

On the board that path is `/sound.mp3`. Replacing the clip does not rebuild the firmware:

```bash
./scripts/flash.sh dev 1125h mp3
```

Mono MP3, 64 kbps, 22050 or 44100 Hz. Stereo is downmixed into the left I2S word. Keep the filename `sound.mp3`. Each `play` repeats the clip **5 times**.

Software volume is **0–100** (default **80**, saved in NVS):

```
vol=50
vol
```

```bash
curl -X POST 'http://petmonitor.local/api/volume?vol=50'
curl http://petmonitor.local/api/volume
curl -X POST 'http://petmonitor.local/api/play?vol=50'
```

Play it from USB serial with `play`, or `POST http://petmonitor.local/api/play`. Cancel with the GPIO40 button or serial `stop`.

## Wi‑Fi (USB serial → STA)

No SoftAP / web portal. Credentials are saved in NVS.

1. Flash firmware and open USB serial @ 115200.
2. Set home Wi‑Fi once:

```
wifi_ssid=YourNetwork
wifi_pass=YourPassword
```

3. Serial prints the DHCP address when connected. Also:
   - Radar setup UI: **http://petmonitor.local/web**
   - Stream: **http://petmonitor.local:81/stream**
   - Radar JSON: **http://petmonitor.local/api/radar**
   - Snapshot: **http://petmonitor.local/capture**

Clear saved Wi‑Fi: `wifi_clear`.

Camera boots in **JPEG HD 1280×720** with dog detection **off**. Detection remains available via `POST /api/detect?on=1` (switches to RGB565 QVGA).

## Local radar setup

**http://petmonitor.local/web** is a chooser. Each button opens a dedicated page (NVS stores active type and re-inits UART baud):

- **LD1125H:** **http://petmonitor.local/web/ld1125h.html**
- **LD2410C:** **http://petmonitor.local/web/ld2410c.html**

```
ESP (petmonitor.local)
  ├─ GET /web                         ← radar chooser (web/index.html)
  ├─ GET /web/ld1125h.html            ← LD1125H UI
  ├─ GET /web/ld2410c.html            ← LD2410C UI
  ├─ GET /api/radar                   ← JSON snapshot (active device)
  ├─ GET|POST /api/radar/device       ← {"type":"ld1125h"|"ld2410c"}
  ├─ GET|POST /api/radar/config       ← device-specific params
  ├─ POST /api/radar/noise            ← LD2410C only
  ├─ live SSE :82/                    ← ~10 Hz EventSource
  └─ GET :81/stream                   ← camera MJPEG (unchanged; not on /web)
```

### LD1125H page

Live (`mov` / `occ` / `none` / **`no breath`** + distance + optional signal), Distance (~120 s) chart, **Calibrate**, Config, Record. No gate-energy panel.

**Goal:** calm breathing stays **`occ`**. The critical moment is a **breathing stop**: after continuous `none` longer than **`breath_stop_s`** (page-local, default 15 s), Live shows **`no breath`**. Body **`mov`** means alive (clears the stop timer). A missed stop (still looking occupied when the chest is still) is worse than a false alarm.

Module config (ASCII UART): **`rmax`**, **`mth1`/`mth2`/`mth3`** (higher = less sensitive; range bands 0–2.8 / 2.8–8 / >8 m), **`test_mode`** (adds `str` signal strength). UI: **Apply** = session-only; **Save** = Apply + module NVM. ESP-local hold timers: **`clear_s`** (bridge one breath after last `occ`/`mov`), **`mov_s`** (NVS). **`breath_stop_s`** is browser-local only.

#### Breath-stop calibration checklist

Low-touch wizard on **`/web/ld1125h.html`**. You press **Start** (and enter puppy distance); the app records/processes and **auto-advances**. Suggestions fill Config only; **Apply** stays manual.

1. **Prep** — Fix radar facing the bed/rest spot; leave beam empty (no person/dog). Start → `test_mode=1` + low `mth`, then ~75 s empty record (noise floor / “not breathing”) → Puppy.
2. **Puppy** — Same aim; tape-measure radar→puppy distance; **calmly sleeping** puppy in beam (breathing only; you stay out). Start → ~120 s calm-breath record → short countdown to Compute (or **Add another distance**).
3. **Compute** — Auto. Places each band’s `mth` **between** empty p95 (floor) and breath p25 (ceiling), **near the ceiling** so a real stop can fall through. Suggests short `clear_s` / `mov_s` and default `breath_stop_s`. Fills Config → Done.
4. **Done** — Optionally clear `test_mode`, then Config **Apply** (try) or **Save** (persist on module). Download cal CSV/JSON; Restart runs Prep again.

Gap **unable** means calm-breath `str` is too close to the empty floor — remount closer, collect longer, or do **not** lower `mth` (that hides a real stop).

Live JSON sample:

```json
{
  "ok": true,
  "device": "ld1125h",
  "age_ms": 120,
  "mode": 2,
  "status_name": "occ",
  "distance_m": 1.25,
  "str": 42.0,
  "test_mode": true,
  "wifi_rssi": -55
}
```

### LD2410C page

Live, Gate energy, Distance, Config (gates / sensitivity / resolution / noise cal), Record — unchanged from before.

```json
{
  "ok": true,
  "device": "ld2410c",
  "age_ms": 40,
  "status": 2,
  "status_name": "stationary",
  "moving_cm": 0,
  "stationary_cm": 40,
  "detect_cm": 40,
  "moving_gates": [0, 4, 12, 28, 6, 0, 0, 0, 0],
  "stationary_gates": [1, 8, 22, 41, 9, 2, 0, 0, 0],
  "resolution_m": 0.2,
  "engineering": true
}
```

`status`: `0` none, `1` moving, `2` stationary, `3` both (`4..6` = noise-cal). `ok:false` + `status_name:"timeout"` = no UART frame ~3 s.

### FastAPI radar ingest — deferred

`src/radar_push.*` is kept but **not compiled**. Re-hook after a working gate/sensitivity set is found. Video pull from `:81/stream` is unchanged.

### Video — `GET http://petmonitor.local:81/stream`

- `multipart/x-mixed-replace` JPEG parts
- **1280×720**, often 80–200 KB each; board ceiling **30 FPS** (`X-Framerate: 30`), delivered rate depends on Wi‑Fi
- Hold the connection open; reconnect when it drops
- Frames leave the board only while a client is reading this URL

### Snapshot — `GET http://petmonitor.local/capture`

One JPEG frame.

### Play — `POST http://petmonitor.local/api/play`

Plays `/sound.mp3` from LittleFS, **5 times**. Optional `?vol=0..100` sets and saves volume first. Returns `{"ok":true,"vol":80}` immediately. `409` if a clip is already playing, `404` if the file was never uploaded.

### Volume — `GET|POST http://petmonitor.local/api/volume`

Software PCM gain **0–100**. `POST` / `GET` with `?vol=50` saves to NVS. Response: `{"ok":true,"vol":50}`.

## Serial

USB CDC @ 115200. Radar log lines (rate-limited ~2 Hz):

- `RADAR moving|stationary|none|both mov=…cm/… still=…cm/… det=…`

USB commands:

- **`wifi_ssid=...`** / **`wifi_pass=...`** — save STA credentials (NVS) and connect
- **`wifi_clear`** — erase saved SSID/password
- **`radar_check`** — probes active radar UART1 (RX=GPIO39 / TX=GPIO38), loopback, raw dump
- **`play`** — play `/sound.mp3` from LittleFS (5×)
- **`stop`** — cancel in-progress play (same as GPIO40 button; no resume)
- **`vol=0..100`** / **`vol`** — set or print software volume (NVS)

Radar parameters and device type are configured from **`/web`**.

## Build / flash

```bash
brew install platformio   # once
./scripts/build.sh dev 1125h     # compile for LD1125H boot default
./scripts/build.sh prod 2410c    # compile for LD2410C boot default
./scripts/flash.sh dev 1125h     # compile + upload (boot as LD1125H)
./scripts/flash.sh prod 2410c mp3  # firmware + data/sound.mp3 (LittleFS)
./scripts/monitor.sh dev 1125h   # flash + serial monitor
```

The `1125h` / `2410c` arg selects env `app_s3_{dev|prod}_{1125h|2410c}` (`PETMONITOR_RADAR_DEFAULT`) and forces that radar at every boot (also written to NVS). Serial monitor shows `RADAR mov 1.23m` / `RADAR occ …` / `RADAR none` (LD1125H) or `RADAR moving|stationary|…` (LD2410C).

Or:

```bash
pio run -e app_s3_dev_1125h
pio run -e app_s3_prod_2410c -t upload
pio run -e app_s3_dev_1125h -t uploadfs
pio device monitor -e app_s3_dev_1125h
```

## Project layout

```
include/board_pins.h              camera + radar + amp pins
src/main.cpp                      boot: Wi‑Fi STA → camera → radarSelect
src/camera_cam.*                  esp_camera (OV3660 JPEG HD default)
src/radar_select.*                NVS device type + hot-switch UART driver
src/radar_ld1125h.*               LD1125H ASCII UART @ 115200 + JSON
src/radar_uart.*                  Shared HardwareSerial(1) for both radar drivers
src/radar_ld2410c.*               LD2410C binary UART @ 256000 + config JSON
src/radar_push.*                  archived FastAPI ingest (not built)
src/speaker.*                     MP3 → MAX98357A (/sound.mp3 on LittleFS, 5×)
src/wifi_http.*                   STA + mDNS + /web + /api/radar* + :81/stream
web/index.html                    radar chooser (embedded)
web/ld2410c.html                  LD2410C radar UI (embedded)
web/ld1125h.html                  LD1125H radar UI (embedded)
include/backend_config.h          fixed backend IP / port / mDNS fallback flags
data/sound.mp3                    clip uploaded with uploadfs (LittleFS)
scripts/                          build / flash / monitor
```
