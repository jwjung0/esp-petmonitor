#include <Arduino.h>
#include <string.h>

#include "board_pins.h"
#include "camera_cam.h"
#include "radar_sensor.h"
#include "web_portal.h"

static void statusRgbOff(void) {
  // Force WS2812 dark so leftover UART-on-48 state does not leave a white LED.
  rgbLedWrite(PIN_STATUS_RGB, 0, 0, 0);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("esp-homeCam boot");
  statusRgbOff();

  // SoftAP first so portal comes up even if camera hangs.
  webPortalBegin();

  if (!cameraCamBegin()) {
    Serial.println("Camera failed — portal still up (radar / blank stream)");
  }

  // Radar after Wi‑Fi/camera so 5V rail can settle; begin probes UART RX.
  radarSensorBegin();
  statusRgbOff();

  Serial.println("Ready — SoftAP HomeCam  http://192.168.4.1/");
}

void loop() {
  radarSensorPoll();
  webPortalLoop();

  // USB Serial → radar command forward (line-oriented).
  static char line[96];
  static size_t len = 0;
  while (Serial.available() > 0) {
    const int c = Serial.read();
    if (c < 0) {
      break;
    }
    if (c == '\n' || c == '\r') {
      if (len > 0) {
        line[len] = '\0';
        if (strcmp(line, "radar_check") == 0) {
          radarSensorCheck();
        } else {
          radarSensorSendCmd(line);
        }
        len = 0;
      }
      continue;
    }
    if (len + 1 < sizeof(line)) {
      line[len++] = static_cast<char>(c);
    } else {
      len = 0;
    }
  }
}
