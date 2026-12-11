// ESP32-S3-N16R8 CAM + HLK-LD2410C + MAX98357A pin map.
#pragma once

// ---- Forbidden / reserved ----
// GPIO 35/36/37 = PSRAM (N16R8)
// GPIO 19/20 = USB D+/D-
// GPIO 43/44 = UART0 TX/RX (USB Serial monitor)
// GPIO 0 = BOOT; 45/46 = strap/LOG
// GPIO 48 = onboard WS2812 — do not use for UART (stays bright).

#define PIN_STATUS_RGB 48

// ---- OV3660 camera (standard ESP32-S3-N16R8 CAM FPC) ----
#define CAM_PIN_PWDN -1
#define CAM_PIN_RESET -1
#define CAM_PIN_XCLK 15
#define CAM_PIN_SIOD 4
#define CAM_PIN_SIOC 5
#define CAM_PIN_D7 16
#define CAM_PIN_D6 17
#define CAM_PIN_D5 18
#define CAM_PIN_D4 12
#define CAM_PIN_D3 10
#define CAM_PIN_D2 8
#define CAM_PIN_D1 9
#define CAM_PIN_D0 11
#define CAM_PIN_VSYNC 6
#define CAM_PIN_HREF 7
#define CAM_PIN_PCLK 13

// Silk URX=IO14 / RTX=IO15 conflict with camera (PCLK=13, XCLK=15).
// Radar on free right-header pins (…41, 40, 39, 38…); 21/47 were previous try.
// Both radars share these pins (swap module when changing type in UI).
// HLK-LD2410C: 256000 8N1. HLK-LD1125H: 115200 8N1 (datasheet).
// VCC=5V. LD1125H silk: UT -> GPIO39 (ESP RX), UR -> GPIO38 (ESP TX).
#define PIN_RADAR_RX 39 // ESP RX <- radar UT (TX)
#define PIN_RADAR_TX 38 // ESP TX -> radar UR (RX)

#define RADAR_UART_BAUD 256000
#define RADAR_LD1125H_BAUD 115200

// MAX98357A I2S. Right header, just below RX, top to bottom: 1, 2, 42, 41.
// GPIO14 is the opposite rail. GPIO2 is the onboard LED — SD, so it stays
// on while the amp is enabled instead of flickering with the I2S data.
// GPIO41/42 are JTAG MTDI/MTMS; USB-JTAG stays on GPIO19/20.
// SD low = shutdown (module has a pulldown). Drive high for left channel.
// VIN = 3V3, GAIN open (9 dB) — 5 V / 12 dB+ exceeds the 1 W speaker.
#define PIN_AMP_BCLK 1
#define PIN_AMP_SD 2
#define PIN_AMP_LRC 42
#define PIN_AMP_DIN 41

// Push to GND (INPUT_PULLUP). Same right header as amp: …41, 40, 39, 38…
// Press cancels in-progress play; release does not resume. Do not use 35–37 (PSRAM).
#define PIN_STOP_BTN 40
