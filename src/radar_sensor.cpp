#include "radar_sensor.h"

#include "board_pins.h"
#include "radar_filter.h"

#include <Arduino.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <ctype.h>
#include <driver/uart.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HardwareSerial RadarUart1(1);
static HardwareSerial RadarUart2(2);
static HardwareSerial *s_uart = &RadarUart1;
static int s_uartNum = 1;
static int s_rxPin = PIN_RADAR_RX;
static int s_txPin = PIN_RADAR_TX;
static size_t s_rxBytes = 0;
static uint8_t s_rawDump[64];
static size_t s_rawDumpLen = 0;

static const size_t kLineCap = 128;
static const char *kNvsNs = "radar";
static const float kDefClearS = 5.0f;
static const float kDefMovS = 1.0f;
static const bool kDefFiltOn = true;
static const float kDefFiltQ = 0.05f;
static const float kDefFiltR = 0.4f;

static char s_line[kLineCap];
static size_t s_len = 0;

static RadarLive s_live = {RADAR_MODE_NONE, 0.f, 0.f, 0};
static float s_filtDist = 0.f;
static uint32_t s_lastMovMs = 0;
static bool s_filterCleared = true;
static RadarConfig s_cfg = {8.f, 60.f, 30.f, 20.f, kDefClearS, kDefMovS,
                            kDefFiltOn, kDefFiltQ, kDefFiltR, false, 0, 0};
static Preferences s_prefs;
// Ignore get_all overwrites briefly after Apply (module ACK/get_all race).
static uint32_t s_cfgHoldUntilMs = 0;
static bool s_preferMthMov = false; // true once we see mth*_mov from module

static float clampf(float v, float lo, float hi) {
  if (v < lo) {
    return lo;
  }
  if (v > hi) {
    return hi;
  }
  return v;
}

static void applyFilterParamsToModule(void) {
  radarFilterSetParams(s_cfg.filt_q, s_cfg.filt_r);
}

static void loadEspLocalFromNvs(void) {
  s_prefs.begin(kNvsNs, true);
  s_cfg.clear_s = clampf(s_prefs.getFloat("clear_s", kDefClearS), 0.5f, 20.f);
  s_cfg.mov_s = clampf(s_prefs.getFloat("mov_s", kDefMovS), 0.5f, 10.f);
  s_cfg.filter_enabled = s_prefs.getBool("filt_on", kDefFiltOn);
  s_cfg.filt_q = clampf(s_prefs.getFloat("filt_q", kDefFiltQ), 0.01f, 0.5f);
  s_cfg.filt_r = clampf(s_prefs.getFloat("filt_r", kDefFiltR), 0.1f, 2.0f);
  s_prefs.end();
  applyFilterParamsToModule();
}

static void saveTimingToNvs(void) {
  s_prefs.begin(kNvsNs, false);
  s_prefs.putFloat("clear_s", s_cfg.clear_s);
  s_prefs.putFloat("mov_s", s_cfg.mov_s);
  s_prefs.end();
}

static void saveFilterToNvs(void) {
  s_prefs.begin(kNvsNs, false);
  s_prefs.putBool("filt_on", s_cfg.filter_enabled);
  s_prefs.putFloat("filt_q", s_cfg.filt_q);
  s_prefs.putFloat("filt_r", s_cfg.filt_r);
  s_prefs.end();
}

static float activeDistance(void) {
  return s_cfg.filter_enabled ? s_filtDist : s_live.distance_raw_m;
}

static void pumpRadarMs(uint32_t ms) {
  const uint32_t t0 = millis();
  while ((millis() - t0) < ms) {
    radarSensorPoll();
    delay(1);
  }
}

static void uartClose(HardwareSerial *u) {
  if (u == nullptr) {
    return;
  }
  u->end();
  delay(20);
}

static void uartOpen(HardwareSerial *u, int rxPin, int txPin) {
  uartClose(u);
  u->setRxBufferSize(1024);
  u->begin(RADAR_UART_BAUD, SERIAL_8N1, rxPin, txPin);
  delay(400);
  while (u->available() > 0) {
    (void)u->read();
  }
  s_len = 0;
  s_rxBytes = 0;
  s_rawDumpLen = 0;
}

static void printRawDump(void) {
  if (s_rawDumpLen == 0) {
    Serial.println("radar raw: (none)");
    return;
  }
  Serial.printf("radar raw %u B:", (unsigned)s_rawDumpLen);
  for (size_t i = 0; i < s_rawDumpLen; ++i) {
    Serial.printf(" %02X", s_rawDump[i]);
  }
  Serial.println();
  Serial.print("radar ascii: ");
  for (size_t i = 0; i < s_rawDumpLen; ++i) {
    const char c = static_cast<char>(s_rawDump[i]);
    Serial.print((c >= 32 && c < 127) ? c : '.');
  }
  Serial.println();
}

static size_t probeOnce(const char *cmd, uint32_t waitMs) {
  const size_t before = s_rxBytes;
  radarSensorSendCmd(cmd);
  pumpRadarMs(waitMs);
  return s_rxBytes - before;
}

static bool uartLoopbackOk(int uartNum) {
  const uart_port_t port =
      (uartNum == 2) ? UART_NUM_2 : UART_NUM_1;
  // Internal peripheral loopback (no Dupont needed).
  if (uart_set_loop_back(port, true) != ESP_OK) {
    Serial.printf("loopback enable fail UART%d\n", uartNum);
    return false;
  }
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_len = 0;
  const char *msg = "LB\n";
  s_uart->write(msg);
  s_uart->flush();
  pumpRadarMs(50);
  uart_set_loop_back(port, false);
  const bool ok = (s_rxBytes >= 3);
  Serial.printf("UART%d internal loopback: %s (%u B)\n", uartNum,
                ok ? "OK" : "FAIL", (unsigned)s_rxBytes);
  printRawDump();
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_len = 0;
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  return ok;
}

bool radarSensorCheck(void) {
  Serial.println("==== radar check start ====");
  Serial.printf("expect: radar TX->GPIO%d  radar RX->GPIO%d  VCC=5V GND\n",
                PIN_RADAR_RX, PIN_RADAR_TX);

  uartClose(&RadarUart1);
  uartClose(&RadarUart2);

  // Fixed pin map only (no TX/RX swap trials).
  s_uart = &RadarUart1;
  s_uartNum = 1;
  s_rxPin = PIN_RADAR_RX;
  s_txPin = PIN_RADAR_TX;
  uartOpen(&RadarUart1, s_rxPin, s_txPin);

  if (!uartLoopbackOk(1)) {
    Serial.println("radar check FAIL: ESP UART1 loopback broken");
  }

  Serial.printf("-- probe UART1 RX=GPIO%d TX=GPIO%d\n", s_rxPin, s_txPin);
  size_t n = probeOnce("get_all", 700);
  if (n == 0) {
    n = probeOnce("VER", 500);
  }
  if (n == 0) {
    const size_t before = s_rxBytes;
    pumpRadarMs(800);
    n = s_rxBytes - before;
  }
  printRawDump();

  const bool found = (n > 0);
  if (found) {
    Serial.printf("radar check PASS (%u bytes)\n", (unsigned)n);
    radarSensorSendCmd("get_all");
    pumpRadarMs(400);
  } else {
    Serial.println("radar check FAIL: no bytes from LD1125H");
    Serial.println("  ESP UART is OK if loopback above said OK.");
    Serial.println("  Then the break is external:");
    Serial.println("  1) LD1125H VCC must be 5V (measure it)");
    Serial.println("  2) Common GND ESP <-> radar");
    Serial.printf("  3) Radar TX -> ESP GPIO%d (URX)\n", PIN_RADAR_RX);
    Serial.printf("  4) Radar RX -> ESP GPIO%d (UTX)\n", PIN_RADAR_TX);
    Serial.println("  5) Module powered? Reseat Duponts");
    Serial.println("  Type radar_check after fixing");
  }

  Serial.printf("active: UART%d RX=GPIO%d TX=GPIO%d @ %d\n", s_uartNum,
                s_rxPin, s_txPin, RADAR_UART_BAUD);
  Serial.println("==== radar check end ====");
  return found;
}

void radarSensorSendCmd(const char *cmd) {
  if (cmd == nullptr || cmd[0] == '\0' || s_uart == nullptr) {
    return;
  }
  s_uart->printf("%s\r\n", cmd);
  s_uart->flush();
  Serial.printf(">> radar: %s\n", cmd);
}

bool radarSensorBegin(void) {
  s_len = 0;
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_live = {RADAR_MODE_NONE, 0.f, 0.f, 0};
  s_filtDist = 0.f;
  s_lastMovMs = 0;
  s_filterCleared = true;
  s_cfg = {8.f, 60.f, 30.f, 20.f, kDefClearS, kDefMovS,
           kDefFiltOn, kDefFiltQ, kDefFiltR, false, 0, 0};
  loadEspLocalFromNvs();
  radarFilterReset();
  Serial.printf("timing clear=%.1fs mov=%.1fs (ESP NVS)\n", s_cfg.clear_s,
                s_cfg.mov_s);
  Serial.printf("filter on=%d Q=%.2f R=%.1f\n", (int)s_cfg.filter_enabled,
                s_cfg.filt_q, s_cfg.filt_r);

  const bool ok = radarSensorCheck();
  if (ok) {
    Serial.println("radar sensor ready");
  }
  return ok;
}

void radarSensorGetLive(RadarLive *out) {
  if (out == nullptr) {
    return;
  }
  *out = s_live;
  out->distance_m = activeDistance();

  const uint32_t now = millis();
  const uint32_t clearMs =
      static_cast<uint32_t>(s_cfg.clear_s * 1000.f + 0.5f);
  const uint32_t movMs = static_cast<uint32_t>(s_cfg.mov_s * 1000.f + 0.5f);

  if (s_live.mode == RADAR_MODE_NONE || s_live.last_ms == 0) {
    out->mode = RADAR_MODE_NONE;
    if (!s_filterCleared) {
      radarFilterReset();
      s_filterCleared = true;
    }
    return;
  }

  // Clearance: hold last presence until clear_s after last detect.
  if ((now - s_live.last_ms) > clearMs) {
    out->mode = RADAR_MODE_NONE;
    if (!s_filterCleared) {
      radarFilterReset();
      s_filterCleared = true;
    }
    return;
  }

  // Movement time: after MOV, keep MOV until mov_s elapses with only OCC.
  if (s_live.mode == RADAR_MODE_OCC && s_lastMovMs != 0 &&
      (now - s_lastMovMs) < movMs) {
    out->mode = RADAR_MODE_MOV;
  }
}

void radarSensorGetConfig(RadarConfig *out) {
  if (out == nullptr) {
    return;
  }
  *out = s_cfg;
}

void radarSensorRequestGetAll(void) { radarSensorSendCmd("get_all"); }

static void sendRadarCmdWait(const char *cmd, uint32_t waitMs) {
  radarSensorSendCmd(cmd);
  pumpRadarMs(waitMs);
}

void radarSensorApplyConfig(float rmax, float mth1, float mth2, float mth3,
                            float clear_s, float mov_s, bool saveModule) {
  s_cfg.rmax = clampf(rmax, 0.4f, 12.f);
  s_cfg.mth1 = clampf(mth1, 10.f, 600.f);
  s_cfg.mth2 = clampf(mth2, 10.f, 300.f);
  s_cfg.mth3 = clampf(mth3, 10.f, 200.f);
  s_cfg.clear_s = clampf(clear_s, 0.5f, 20.f);
  s_cfg.mov_s = clampf(mov_s, 0.5f, 10.f);
  s_cfg.valid = true;
  s_cfg.seq++;
  s_cfg.updated_ms = millis();
  // Hold local cfg so late get_all / echoes cannot snap values back.
  s_cfgHoldUntilMs = millis() + 4000;
  saveTimingToNvs();

  char buf[48];
  // Send both naming styles (ESPHome uses mth1=; get_all often prints mth1_mov).
  snprintf(buf, sizeof(buf), "mth1_mov=%.0f", s_cfg.mth1);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "mth2_mov=%.0f", s_cfg.mth2);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "mth3_mov=%.0f", s_cfg.mth3);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "mth1=%.0f", s_cfg.mth1);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "mth2=%.0f", s_cfg.mth2);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "mth3=%.0f", s_cfg.mth3);
  sendRadarCmdWait(buf, 150);
  snprintf(buf, sizeof(buf), "rmax=%.1f", s_cfg.rmax);
  sendRadarCmdWait(buf, 150);
  if (saveModule) {
    sendRadarCmdWait("save", 250);
  }
  // Skip immediate get_all — it raced and restored old values into s_cfg/UI.
  Serial.printf(">> apply done preferMthMov=%d (Reload to verify)\n",
                (int)s_preferMthMov);
}

void radarSensorApplyFilterConfig(bool enabled, float q, float r) {
  s_cfg.filter_enabled = enabled;
  s_cfg.filt_q = clampf(q, 0.01f, 0.5f);
  s_cfg.filt_r = clampf(r, 0.1f, 2.0f);
  applyFilterParamsToModule();
  saveFilterToNvs();
  s_cfg.seq++;
  s_cfg.updated_ms = millis();
  Serial.printf(">> filter on=%d Q=%.2f R=%.1f\n", (int)s_cfg.filter_enabled,
                s_cfg.filt_q, s_cfg.filt_r);
}

static void trimInPlace(char *s) {
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char)s[n - 1])) {
    s[--n] = '\0';
  }
  size_t i = 0;
  while (s[i] != '\0' && isspace((unsigned char)s[i])) {
    ++i;
  }
  if (i > 0) {
    memmove(s, s + i, n - i + 1);
  }
}

static void setConfigKey(const char *key, float value) {
  if (millis() < s_cfgHoldUntilMs) {
    return;
  }
  bool touched = false;
  if (strcmp(key, "rmax") == 0) {
    s_cfg.rmax = value;
    touched = true;
  } else if (strcmp(key, "mth1") == 0 || strcmp(key, "mth1_mov") == 0 ||
             strcmp(key, "th1_mov") == 0) {
    if (strcmp(key, "mth1_mov") == 0 || strcmp(key, "th1_mov") == 0) {
      s_preferMthMov = true;
    }
    s_cfg.mth1 = value;
    touched = true;
  } else if (strcmp(key, "mth2") == 0 || strcmp(key, "mth2_mov") == 0 ||
             strcmp(key, "th2_mov") == 0) {
    if (strcmp(key, "mth2_mov") == 0 || strcmp(key, "th2_mov") == 0) {
      s_preferMthMov = true;
    }
    s_cfg.mth2 = value;
    touched = true;
  } else if (strcmp(key, "mth3") == 0 || strcmp(key, "mth3_mov") == 0 ||
             strcmp(key, "th3_mov") == 0) {
    if (strcmp(key, "mth3_mov") == 0 || strcmp(key, "th3_mov") == 0) {
      s_preferMthMov = true;
    }
    s_cfg.mth3 = value;
    touched = true;
  }
  if (!touched) {
    return;
  }
  s_cfg.valid = true;
  s_cfg.seq++;
  s_cfg.updated_ms = millis();
}

static bool tryParseConfigLine(const char *line) {
  if (strchr(line, ',') != nullptr) {
    return false;
  }

  static const char *kKeys[] = {
      "mth1_mov", "mth2_mov", "mth3_mov", "th1_mov", "th2_mov", "th3_mov",
      "mth1",     "mth2",     "mth3",     "rmax",
  };

  bool any = false;
  for (size_t i = 0; i < sizeof(kKeys) / sizeof(kKeys[0]); ++i) {
    const char *key = kKeys[i];
    const size_t keyLen = strlen(key);

    char isPat[40];
    snprintf(isPat, sizeof(isPat), "%s is ", key);
    const char *hit = strstr(line, isPat);
    if (hit != nullptr) {
      setConfigKey(key, strtof(hit + strlen(isPat), nullptr));
      any = true;
      continue;
    }

    char eqPat[40];
    snprintf(eqPat, sizeof(eqPat), "%s=", key);
    hit = strstr(line, eqPat);
    if (hit != nullptr) {
      if (hit > line) {
        const char prev = hit[-1];
        if (isalnum((unsigned char)prev) || prev == '_') {
          continue;
        }
      }
      setConfigKey(key, strtof(hit + keyLen + 1, nullptr));
      any = true;
    }
  }
  return any;
}

static void handleLine(char *line) {
  trimInPlace(line);
  if (line[0] == '\0') {
    return;
  }

  const bool moving = (strncmp(line, "mov", 3) == 0);
  const bool occ = (strncmp(line, "occ", 3) == 0);
  char *eq = strchr(line, '=');

  if ((moving || occ) && eq != nullptr && eq[1] != '\0') {
    float dist = strtof(eq + 1, nullptr);
    const uint32_t now = millis();
    s_live.mode = moving ? RADAR_MODE_MOV : RADAR_MODE_OCC;
    s_live.distance_raw_m = dist;
    s_filtDist = radarFilterUpdate(dist);
    s_live.distance_m = activeDistance();
    s_live.last_ms = now;
    s_filterCleared = false;
    if (moving) {
      s_lastMovMs = now;
    }
    // Rate-limit USB CDC spam so Serial does not stall loop()/UART drain.
    static uint32_t s_lastLogMs = 0;
    if ((now - s_lastLogMs) >= 500) {
      s_lastLogMs = now;
      Serial.printf("%s %.2f m (raw %.2f)\n", moving ? "MOV" : "OCC",
                    s_live.distance_m, dist);
    }
    return;
  }

  tryParseConfigLine(line);
  Serial.printf("RADAR: %s\n", line);
}

void radarSensorPoll(void) {
  if (s_uart == nullptr) {
    return;
  }
  while (s_uart->available() > 0) {
    const int c = s_uart->read();
    if (c < 0) {
      break;
    }
    s_rxBytes++;
    if (s_rawDumpLen < sizeof(s_rawDump)) {
      s_rawDump[s_rawDumpLen++] = static_cast<uint8_t>(c);
    }

    if (c == '\n') {
      s_line[s_len] = '\0';
      handleLine(s_line);
      s_len = 0;
      continue;
    }

    if (c == '\r') {
      continue;
    }

    if (s_len + 1 < kLineCap) {
      s_line[s_len++] = static_cast<char>(c);
    } else {
      s_len = 0;
    }
  }
}
