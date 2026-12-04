# esp-petmonitor

ESP32-S3 pet camera firmware: **OV3660** HD MJPEG + **HLK-LD1125H** 24 GHz radar (MOV/OCC presence / breathing proxy). Wi‑Fi STA credentials live in NVS (set over USB serial). FastAPI pulls MJPEG video; the board **pushes** radar over an SSE-framed ingest stream. PlatformIO + Arduino framework; board setup matches `esp-autoDriving` (N16R8 OPI PSRAM); radar UART parse matches `esp-radarsensor`.

## Hardware

| Part                 | Role                                      |
| -------------------- | ----------------------------------------- |
| ESP32-S3-N16R8 CAM   | MCU + Wi‑Fi (setup AP → STA) + camera FPC |
| OV3660 (120deg 75MM) | Camera module (board connector)           |
| HLK-LD1125H          | 24 GHz presence / micro-motion radar      |
| MAX98357A            | I2S class-D speaker amp                   |
| 1609 8 Ω 1 W         | Speaker                                   |

### BOM (KRW)

| Part               | Qty | Price      |
| ------------------ | --- | ---------- |
| ESP32-S3 N16R8 CAM | 1   | 6,150      |
| OV3660             | 1   | 7,900      |
| HLK-LD1125H        | 1   | 14,000     |
| MAX98357A          | 1   | 1,350      |
| 1609 8 Ω 1 W       | 1   | 410        |
| **Total**          |     | **29,810** |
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

| LD1125H | ESP32-S3                  |
| ------- | ------------------------- |
| VCC     | 5V / VIN                  |
| GND     | GND                       |
| TX      | **GPIO21** (ESP RX / URX) |
| RX      | **GPIO47** (ESP TX / UTX) |

UART: **115200 8N1**. Mount the module a few cm from the Wi‑Fi antenna to reduce false triggers. Do **not** use GPIO48 for UART — it is the onboard WS2812 (bright white when driven).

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
./scripts/flash.sh dev mp3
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
   - Stream: **http://petmonitor.local:81/stream**
   - Radar (local): **http://petmonitor.local/api/live**
   - Snapshot: **http://petmonitor.local/capture**

Clear saved Wi‑Fi: `wifi_clear`.

Camera boots in **JPEG HD 1280×720** with dog detection **off**. Detection remains available via `POST /api/detect?on=1` (switches to RGB565 QVGA).

## FastAPI contract (video pull + radar push)

Next.js / mobile talk to FastAPI only. Video is still pulled from the ESP; radar is pushed by the ESP.

```
ESP (petmonitor.local)
  ├─ GET :81/stream                         ← FastAPI pulls HD MJPEG
  ├─ GET /api/live                          ← optional local poll
  └─ POST http://<backend-lan-ip>:8120/api/radar/ingest  → radar (~4 Hz)
         ↓
FastAPI (:8120 on LAN; Cloudflare Tunnel for the site)
  ├─ save on  → video file + radar log (each row stamped with receive ts)
  └─ relay    → /stream + /api/live[/sse] to Next.js / app
```

### Video — `GET http://petmonitor.local:81/stream`

- `multipart/x-mixed-replace` JPEG parts
- **1280×720**, often 80–200 KB each; board ceiling **30 FPS** (`X-Framerate: 30`), delivered rate depends on Wi‑Fi
- Hold the connection open; reconnect when it drops
- Frames leave the board only while a client is reading this URL

### Radar push — `POST {backend}/api/radar/ingest`

Fixed FastAPI LAN IP is selected at **build time** (`dev` vs `prod`). Same pattern as backend `PETCAM_BASE_URL` for video.

| Mode | Env | Bake-in target |
| ---- | --- | -------------- |
| **dev** | `app_s3_dev` | `http://192.168.45.106:8120` (mDNS fallback on) |
| **prod** | `app_s3_prod` | `http://192.168.45.131:8120` (mDNS off) |

Runtime override over USB (NVS, wins over bake-in):

```
backend_url=http://192.168.45.106:8120
push_token=
```

Path is always `/api/radar/ingest` on port **8120**. Dotted IPv4 only — no DNS / `.local` / public hostname.

Priority: NVS `backend_url=` → compile-time `PETMONITOR_BACKEND_IP` → (dev only) mDNS `_petmonitor._tcp` when `PETMONITOR_MDNS_FALLBACK=1`.

Clear NVS override/cache with `backend_clear` (falls back to the bake-in IP, or mDNS on a **dev** build with empty bake-in).

```
backend_clear
```

When STA is up, the board opens a long-lived chunked POST with `Content-Type: text/event-stream` and writes:

```
data: occ,0.90,120

```

Same wire fields as local `/api/live` (no `ts` — FastAPI stamps receive time). Reconnects with backoff on failure.

### Radar local — `GET http://petmonitor.local/api/live`

- `Content-Type: text/plain`
- One line, split on `,`, no spaces, fixed positions:

```
occ,0.90,120
```

| Index | Field    | Rule                                                                                   |
| ----- | -------- | -------------------------------------------------------------------------------------- |
| 0     | `mode`   | `none`, `mov`, or `occ`. Unknown → treat as `none`.                                    |
| 1     | `dis`    | meters, always two decimals (`%.2f`). UART distance. Still sent when `mode` is `none`. |
| 2     | `age_ms` | integer ms since last mov/occ UART line; `0` if never reported.                        |

`mov` ≈ larger motion. `occ` ≈ small motion / presence. `none` ≈ no presence (including after clearance with no new target).

### Snapshot — `GET http://petmonitor.local/capture`

One JPEG frame.

### Play — `POST http://petmonitor.local/api/play`

Plays `/sound.mp3` from LittleFS, **5 times**. Optional `?vol=0..100` sets and saves volume first. Returns `{"ok":true,"vol":80}` immediately. `409` if a clip is already playing, `404` if the file was never uploaded.

### Volume — `GET|POST http://petmonitor.local/api/volume`

Software PCM gain **0–100**. `POST` / `GET` with `?vol=50` saves to NVS. Response: `{"ok":true,"vol":50}`.

### Save / relay (backend)

- **Save on:** store feeds separately. Write JPEGs to a video file (MJPEG in MP4 or AVI, 8 fps). Append radar lines to a log. Prefix each stored radar line with UTC ISO-8601 ms receive time (`ts`). Stamp each video frame with its own `ts`. Save off closes both; the next save-on starts a new pair. Align later by `ts`.

Saved radar row example (ESP does not send `ts`):

```
2026-12-01T03:50:00.123Z,occ,0.90,120
```

- **Relay:** FastAPI `GET /stream` repeats MJPEG; `GET /api/live` / `GET /api/live/sse` serve stamped radar from the push ingest. Viewers never open `petmonitor.local`.

## Serial

USB CDC @ 115200. Detection lines:

- `MOV 1.23 m` / `OCC 0.85 m` (rate-limited ~2 Hz)

Type a radar command and press Enter to forward (`get_all`, `rmax=8`, `mth1=60`, `save`, …).

USB commands:

- **`wifi_ssid=...`** / **`wifi_pass=...`** — save STA credentials (NVS) and connect
- **`wifi_clear`** — erase saved SSID/password
- **`radar_check`** — probes UART pins (URX=GPIO21 / UTX=GPIO47), loopback, raw hex dump
- **`backend_url=http://A.B.C.D:8120`** — fixed FastAPI LAN IP (NVS; overrides bake-in)
- **`push_token=...`** — optional ingest token (NVS, `X-Petcam-Token`)
- **`backend_clear`** — erase NVS URL/cache → compile-time IP or mDNS fallback
- **`play`** — play `/sound.mp3` from LittleFS (5×)
- **`stop`** — cancel in-progress play (same as GPIO40 button; no resume)
- **`vol=0..100`** / **`vol`** — set or print software volume (NVS)

## Build / flash

```bash
brew install platformio   # once
./scripts/build.sh dev        # compile (→ 192.168.45.106:8120)
./scripts/build.sh prod       # compile (→ 192.168.45.131:8120)
./scripts/flash.sh dev        # compile + upload firmware
./scripts/flash.sh prod mp3   # firmware + data/sound.mp3 (LittleFS)
./scripts/monitor.sh dev      # flash + serial monitor
```

Or:

```bash
pio run -e app_s3_dev
pio run -e app_s3_prod -t upload
pio run -e app_s3_dev -t uploadfs   # same LittleFS upload as ./scripts/flash.sh dev mp3
pio device monitor -e app_s3_dev
```

## Project layout

```
include/board_pins.h              camera + radar + amp pins
src/main.cpp                      boot: Wi‑Fi STA → camera → radar → push
src/camera_cam.*                  esp_camera (OV3660 JPEG HD default)
src/radar_sensor.*                LD1125H UART + NVS timing
src/radar_push.*                  SSE chunked POST ingest to FastAPI
src/speaker.*                     MP3 → MAX98357A (/sound.mp3 on LittleFS, 5×)
src/wifi_http.*                   STA + mDNS + /api/live + :81/stream
include/backend_config.h          fixed backend IP / port / mDNS fallback flags
data/sound.mp3                   clip uploaded with uploadfs (LittleFS)
scripts/                          build / flash / monitor
```
