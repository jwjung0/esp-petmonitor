# esp-petcam

ESP32-S3 pet camera firmware: **OV3660** HD MJPEG + **HLK-LD1125H** 24 GHz radar (MOV/OCC presence / breathing proxy). Wi‑Fi STA credentials live in NVS (set over USB serial). FastAPI pulls MJPEG video; the board **pushes** radar over an SSE-framed ingest stream. PlatformIO + Arduino framework; board setup matches `esp-autoDriving` (N16R8 OPI PSRAM); radar UART parse matches `esp-radarsensor`.

## Hardware

| Part                 | Role                                      |
| -------------------- | ----------------------------------------- |
| ESP32-S3-N16R8 CAM   | MCU + Wi‑Fi (setup AP → STA) + camera FPC |
| OV3660 (120deg 75MM) | Camera module (board connector)           |
| HLK-LD1125H          | 24 GHz presence / micro-motion radar      |

### BOM (KRW)

| Part               | Qty | Price      |
| ------------------ | --- | ---------- |
| ESP32-S3 N16R8 CAM | 1   | 6,150      |
| OV3660             | 1   | 7,900      |
| HLK-LD1125H        | 1   | 14,000     |
| **Total**          |     | **28,050** |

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

## Wi‑Fi (USB serial → STA)

No SoftAP / web portal. Credentials are saved in NVS.

1. Flash firmware and open USB serial @ 115200.
2. Set home Wi‑Fi once:

```
wifi_ssid=YourNetwork
wifi_pass=YourPassword
```

3. Serial prints the DHCP address when connected. Also:
   - Stream: **http://petcam.local:81/stream**
   - Radar (local): **http://petcam.local/api/live**
   - Snapshot: **http://petcam.local/capture**

Clear saved Wi‑Fi: `wifi_clear`.

Camera boots in **JPEG HD 1280×720** with dog detection **off**. Detection remains available via `POST /api/detect?on=1` (switches to RGB565 QVGA).

## FastAPI contract (video pull + radar push)

Next.js / mobile talk to FastAPI only. Video is still pulled from the ESP; radar is pushed by the ESP.

```
ESP (petcam.local)
  ├─ GET :81/stream              ← FastAPI pulls HD MJPEG
  ├─ GET /api/live               ← optional local poll
  └─ POST {backend}/api/radar/ingest  → SSE-framed radar push (~4 Hz)
         ↓
FastAPI
  ├─ save on  → video file + radar log (each row stamped with receive ts)
  └─ relay    → /stream + /api/live[/sse] to Next.js / app
```

### Video — `GET http://petcam.local:81/stream`

- `multipart/x-mixed-replace` JPEG parts
- About **8 FPS**, **1280×720**, often 80–200 KB each
- Response header `X-Framerate: 8`
- Hold the connection open; reconnect when it drops
- Frames leave the board only while a client is reading this URL

### Radar push — `POST {backend}/api/radar/ingest`

**Plug-and-play:** after Wi‑Fi setup, the board browses mDNS `_petmonitor._tcp` (instance `petmonitor`), caches IP:port in NVS, and POSTs to `/api/radar/ingest`. No serial URL needed.

| Field | Value |
| ----- | ----- |
| Type | `_petmonitor._tcp` |
| Instance | `petmonitor` |
| Port | `8120` (from service) |
| Path | `/api/radar/ingest` |

Boot order: try NVS cache → on fail, browse again. Push failures re-browse and refresh NVS.

Optional last-resort override (USB serial, dotted IPv4 only — no DNS / `.local`):

```
backend_url=http://192.168.45.10:8120
push_token=
backend_clear
```

When STA is up, the board opens a long-lived chunked POST with `Content-Type: text/event-stream` and writes:

```
data: occ,0.90,120

```

Same wire fields as local `/api/live` (no `ts` — FastAPI stamps receive time). Reconnects with backoff on failure.

### Radar local — `GET http://petcam.local/api/live`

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

### Snapshot — `GET http://petcam.local/capture`

One JPEG frame.

### Save / relay (backend)

- **Save on:** store feeds separately. Write JPEGs to a video file (MJPEG in MP4 or AVI, 8 fps). Append radar lines to a log. Prefix each stored radar line with UTC ISO-8601 ms receive time (`ts`). Stamp each video frame with its own `ts`. Save off closes both; the next save-on starts a new pair. Align later by `ts`.

Saved radar row example (ESP does not send `ts`):

```
2026-12-01T03:50:00.123Z,occ,0.90,120
```

- **Relay:** FastAPI `GET /stream` repeats MJPEG; `GET /api/live` / `GET /api/live/sse` serve stamped radar from the push ingest. Viewers never open `petcam.local`.

## Serial

USB CDC @ 115200. Detection lines:

- `MOV 1.23 m (raw 1.25)` / `OCC 0.85 m (raw 0.90)` (rate-limited ~2 Hz)

Type a radar command and press Enter to forward (`get_all`, `rmax=8`, `mth1=60`, `save`, …).

USB commands:

- **`wifi_ssid=...`** / **`wifi_pass=...`** — save STA credentials (NVS) and connect
- **`wifi_clear`** — erase saved SSID/password
- **`radar_check`** — probes UART pins (URX=GPIO21 / UTX=GPIO47), loopback, raw hex dump
- **`backend_url=http://A.B.C.D:8120`** — last-resort IPv4 override (no DNS)
- **`push_token=...`** — optional ingest token (NVS)
- **`backend_clear`** — erase override/cache → browse again

## Build / flash

```bash
brew install platformio   # once
./scripts/build.sh        # compile
./scripts/flash.sh        # compile + upload
./scripts/monitor.sh      # flash + serial monitor
```

Or:

```bash
pio run -e app_s3
pio run -e app_s3 -t upload
pio device monitor -e app_s3
```

## Project layout

```
include/board_pins.h              camera + radar pins
src/main.cpp                      boot: Wi‑Fi STA → camera → radar → push
src/camera_cam.*                  esp_camera (OV3660 JPEG HD default)
src/radar_sensor.*                LD1125H UART + NVS timing
src/radar_push.*                  SSE chunked POST ingest to FastAPI
src/radar_filter.*                1D Kalman (unused by /api/live)
src/wifi_http.*                   STA + mDNS + /api/live + :81/stream
scripts/                          build / flash / monitor
```
