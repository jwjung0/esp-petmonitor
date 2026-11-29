# esp-homeCam

ESP32-S3 SoftAP home camera firmware: **OV3660** live MJPEG + **HLK-LD1125H** 24 GHz radar (MOV/OCC presence / breathing proxy) on one offline web portal. PlatformIO + Arduino framework; board setup matches `esp-autoDriving` (N16R8 OPI PSRAM); radar UART parse matches `esp-radarsensor`.

## Hardware

| Part                 | Role                                 |
| -------------------- | ------------------------------------ |
| ESP32-S3-N16R8 CAM   | MCU + SoftAP + camera FPC            |
| OV3660 (120deg 75MM) | Camera module (board connector)      |
| HLK-LD1125H          | 24 GHz presence / micro-motion radar |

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

## SoftAP portal

1. Flash firmware and power the board.
2. Join Wi‑Fi AP **`HomeCam`** (open / no password).
3. Open one of:
   - **http://192.168.4.1/**
   - **http://homecam.local/** (mDNS)
   - **http://homecam.monitor/** (SoftAP DNS catch-all)

**UI**

- Live camera (`http://192.168.4.1:81/stream` MJPEG — separate port so radar API stays responsive)
- **Video** and **Radar filter** on/off switches in the portal toolbar
- Radar mode MOV / OCC + distance (UI single-flight polls `/api/live` every 250 ms; on-screen `age` / `poll` for lag diagnosis)
- Offline canvas chart (~60 s)
- Snapshot: **http://192.168.4.1/capture**
- JSON: **http://192.168.4.1/api/live**

OCC ≈ small motion / static presence (breathing proxy). MOV ≈ larger motion. No dedicated vitals UART mode on LD1125H.

## Serial

USB CDC @ 115200. Detection lines:

- `MOV 1.23 m (raw 1.25)` / `OCC 0.85 m (raw 0.90)` (rate-limited ~2 Hz)

Type a radar command and press Enter to forward (`get_all`, `rmax=8`, `mth1=60`, `save`, …).

USB command **`radar_check`** probes the configured pins (URX=GPIO21 / UTX=GPIO47), runs UART loopback, and prints a raw hex dump.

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
include/board_pins.h   camera + radar pins
src/main.cpp           boot order: SoftAP → camera → radar
src/camera_cam.*       esp_camera (OV3660 JPEG)
src/radar_sensor.*     LD1125H UART + NVS timing/filter
src/radar_filter.*     1D Kalman on distance
src/web_portal.*       SoftAP + esp_http_server
src/web_page.h         embedded portal HTML
web/index.html         edit UI here, then regenerate web_page.h
scripts/               build / flash / monitor
```

Regenerate embedded HTML after editing `web/index.html`:

```bash
python3 - <<'PY'
from pathlib import Path
src = Path('web/index.html').read_text()
Path('src/web_page.h').write_text(
    '#pragma once\n#include <Arduino.h>\n\n'
    'static const char WEB_PAGE_HTML[] PROGMEM = R"HOMECAMHTML(\n'
    + src + '\n)HOMECAMHTML";\n')
PY
```
