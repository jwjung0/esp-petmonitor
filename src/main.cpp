#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "board_pins.h"
#include "camera_cam.h"
#include "dog_detect.h"
#include "radar_push.h"
#include "radar_sensor.h"
#include "speaker.h"
#include "wifi_http.h"

static void statusRgbOff(void) {
  // Force WS2812 dark so leftover UART-on-48 state does not leave a white LED.
  rgbLedWrite(PIN_STATUS_RGB, 0, 0, 0);
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println();
  Serial.println("esp-petmonitor boot");
  statusRgbOff();
  speakerBegin();
  pinMode(PIN_STOP_BTN, INPUT_PULLUP);

  wifiHttpBegin();

  if (!cameraCamBegin()) {
    Serial.println("Camera failed — Wi‑Fi / radar still up");
  } else if (!dogDetectBegin()) {
    Serial.println("Dog detect failed — stream still up without boxes");
  }

  // Radar after Wi‑Fi/camera so 5V rail can settle; begin probes UART RX.
  radarSensorBegin();
  radarPushBegin();
  statusRgbOff();

  Serial.println("Ready — STA + stream :81 + radar push");
}

void loop() {
  radarSensorPoll();
  radarPushPoll();
  wifiHttpLoop();

  // GPIO40 stop button: falling edge cancels play (release does not resume).
  {
    static int lastStable = HIGH;
    static int lastRaw = HIGH;
    static uint32_t lastChangeMs = 0;
    const int raw = digitalRead(PIN_STOP_BTN);
    const uint32_t now = millis();
    if (raw != lastRaw) {
      lastRaw = raw;
      lastChangeMs = now;
    } else if (raw != lastStable && (now - lastChangeMs) >= 40) {
      lastStable = raw;
      if (lastStable == LOW) {
        speakerStop();
      }
    }
  }

  // USB Serial command line.
  static char line[160];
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
        } else if (strcmp(line, "wifi_clear") == 0) {
          wifiHttpClearWifi();
        } else if (strncmp(line, "wifi_ssid=", 10) == 0) {
          wifiHttpSetSsid(line + 10);
        } else if (strncmp(line, "wifi_pass=", 10) == 0) {
          wifiHttpSetPass(line + 10);
        } else if (strcmp(line, "backend_clear") == 0) {
          radarPushClear();
        } else if (strncmp(line, "backend_url=", 12) == 0) {
          radarPushSetBackendUrl(line + 12);
        } else if (strncmp(line, "push_token=", 11) == 0) {
          radarPushSetToken(line + 11);
        } else if (strcmp(line, "play") == 0) {
          speakerPlay();
        } else if (strcmp(line, "stop") == 0) {
          speakerStop();
        } else if (strncmp(line, "vol=", 4) == 0) {
          speakerSetVolume(atoi(line + 4));
        } else if (strcmp(line, "vol") == 0) {
          Serial.printf("vol=%d\n", speakerGetVolume());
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
