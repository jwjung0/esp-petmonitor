// ESP32-S3-N16R8 CAM + HLK-LD1125H pin map.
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
// Header order …48, 47, 21… — keep UTX=47, URX=21 (skip 48 = WS2812).
#define PIN_RADAR_RX 21 // ESP URX <- radar TX
#define PIN_RADAR_TX 47 // ESP UTX -> radar RX

#define RADAR_UART_BAUD 115200
