#include "radar_ld1125h.h"

#include "board_pins.h"
#include "radar_uart.h"

#include <Arduino.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <ctype.h>
#include <driver/uart.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HardwareSerial *s_uart = nullptr;
static int s_uartNum = 1;
static int s_rxPin = PIN_RADAR_RX;
static int s_txPin = PIN_RADAR_TX;
static size_t s_rxBytes = 0;
static uint8_t s_rawDump[64];
static size_t s_rawDumpLen = 0;
static bool s_open = false;
static int s_baud = RADAR_LD1125H_BAUD;

static const size_t kLineCap = 128;
static const char *kNvsNs = "radar";
static const float kDefClearS = 5.0f;
static const float kDefMovS = 1.0f;
static const uint32_t kLiveTimeoutMs = 3000;

static char s_line[kLineCap];
static size_t s_len = 0;

static RadarLd1125hLive s_live = {RADAR_LD1125H_MODE_NONE, 0.f, 0.f, 0.f, false,
                                  0};
static uint32_t s_lastMovMs = 0;
static RadarLd1125hConfig s_cfg = {6.f, 60.f, 30.f, 20.f, kDefClearS, kDefMovS,
                                   false, false, 0, 0};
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

static void loadEspLocalFromNvs(void) {
  s_prefs.begin(kNvsNs, true);
  s_cfg.clear_s = clampf(s_prefs.getFloat("clear_s", kDefClearS), 0.5f, 20.f);
  s_cfg.mov_s = clampf(s_prefs.getFloat("mov_s", kDefMovS), 0.5f, 10.f);
  s_cfg.test_mode = s_prefs.getBool("test_mode", false);
  s_prefs.end();
}

static void saveEspLocalToNvs(void) {
  s_prefs.begin(kNvsNs, false);
  s_prefs.putFloat("clear_s", s_cfg.clear_s);
  s_prefs.putFloat("mov_s", s_cfg.mov_s);
  s_prefs.putBool("test_mode", s_cfg.test_mode);
  s_prefs.end();
}

static void pumpRadarMs(uint32_t ms) {
  const uint32_t t0 = millis();
  while ((millis() - t0) < ms) {
    radarLd1125hPoll();
    delay(1);
  }
}

static void uartClose(HardwareSerial *u) {
  if (u == nullptr) {
    return;
  }
  u->end();
  delay(20);
  s_open = false;
}

static void uartOpenAt(HardwareSerial *u, int rxPin, int txPin, int baud) {
  uartClose(u);
  u->setRxBufferSize(1024);
  u->begin(baud, SERIAL_8N1, rxPin, txPin);
  s_baud = baud;
  delay(400);
  while (u->available() > 0) {
    (void)u->read();
  }
  s_len = 0;
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_open = true;
}

static void uartOpen(HardwareSerial *u, int rxPin, int txPin) {
  uartOpenAt(u, rxPin, txPin, s_baud);
}

static void printRawDump(void) {
  if (s_rawDumpLen == 0) {
    Serial.println("radar raw: (none)");
    return;
  }
  Serial.printf("radar raw %u B:", (unsigned)s_rawDumpLen);
  for (size_t i = 0; i < s_rawDumpLen; ++i) {
    Serial.printf(" %02X", (unsigned)s_rawDump[i]);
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
  radarLd1125hSendCmd(cmd);
  pumpRadarMs(waitMs);
  return s_rxBytes - before;
}

static bool uartLoopbackOk(int uartNum) {
  const uart_port_t port = (uartNum == 2) ? UART_NUM_2 : UART_NUM_1;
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

static size_t probeOnceAt115200(void) {
  uartOpenAt(s_uart, PIN_RADAR_RX, PIN_RADAR_TX, RADAR_LD1125H_BAUD);
  Serial.printf("-- probe UART1 RX=GPIO%d TX=GPIO%d @ %d\n", PIN_RADAR_RX,
                PIN_RADAR_TX, RADAR_LD1125H_BAUD);
  size_t n = probeOnce("get_all", 900);
  if (n == 0) {
    n = probeOnce("VER", 600);
  }
  if (n == 0) {
    n = probeOnce("rmax", 500);
  }
  if (n == 0) {
    const size_t before = s_rxBytes;
    pumpRadarMs(1200); // listen for unsolicited mov/occ reports
    n = s_rxBytes - before;
  }
  printRawDump();
  return n;
}

bool radarLd1125hCheck(void) {
  Serial.println("==== radar LD1125H check start ====");
  Serial.printf("expect: radar UT->GPIO%d  radar UR->GPIO%d  VCC=5V GND @ %d\n",
                PIN_RADAR_RX, PIN_RADAR_TX, RADAR_LD1125H_BAUD);

  s_uart = &radarUart();
  uartClose(s_uart);

  s_uartNum = 1;
  s_rxPin = PIN_RADAR_RX;
  s_txPin = PIN_RADAR_TX;
  s_baud = RADAR_LD1125H_BAUD;

  uartOpenAt(s_uart, s_rxPin, s_txPin, s_baud);
  if (!uartLoopbackOk(1)) {
    Serial.println("radar check FAIL: ESP UART1 loopback broken");
  }

  const size_t n = probeOnceAt115200();
  const bool found = (n > 0);
  if (found) {
    Serial.printf("radar check PASS (%u bytes) @ %d baud\n", (unsigned)n,
                  s_baud);
    radarLd1125hSendCmd("get_all");
    pumpRadarMs(400);
  } else {
    uartOpenAt(s_uart, s_rxPin, s_txPin, s_baud);
    Serial.println("radar check FAIL: no bytes from LD1125H");
    Serial.println("  ESP UART is OK if loopback above said OK.");
    Serial.println("  Then the break is external:");
    Serial.println("  1) LD1125H VCC must be 5V (measure it)");
    Serial.println("  2) Common GND ESP <-> radar");
    Serial.printf("  3) Radar UT -> ESP GPIO%d\n", PIN_RADAR_RX);
    Serial.printf("  4) Radar UR -> ESP GPIO%d\n", PIN_RADAR_TX);
    Serial.printf("  5) Baud %d only — module powered?\n", RADAR_LD1125H_BAUD);
    Serial.println("  Type radar_check after fixing");
  }

  Serial.printf("active: UART%d RX=GPIO%d TX=GPIO%d @ %d\n", s_uartNum, s_rxPin,
                s_txPin, s_baud);
  Serial.println("==== radar LD1125H check end ====");
  return found;
}

void radarLd1125hSendCmd(const char *cmd) {
  if (cmd == nullptr || cmd[0] == '\0' || s_uart == nullptr || !s_open) {
    return;
  }
  s_uart->printf("%s\r\n", cmd);
  s_uart->flush();
  Serial.printf(">> radar: %s\n", cmd);
}

void radarLd1125hEnd(void) {
  if (s_uart == nullptr) {
    s_uart = &radarUart();
  }
  uartClose(s_uart);
  s_live = {RADAR_LD1125H_MODE_NONE, 0.f, 0.f, 0.f, false, 0};
  s_lastMovMs = 0;
  s_len = 0;
}

static void resetLiveAndLoadNvs(void) {
  s_len = 0;
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_live = {RADAR_LD1125H_MODE_NONE, 0.f, 0.f, 0.f, false, 0};
  s_lastMovMs = 0;
  s_cfg = {6.f, 60.f, 30.f, 20.f, kDefClearS, kDefMovS, false, false, 0, 0};
  loadEspLocalFromNvs();
  Serial.printf("radar LD1125H UART1 RX=GPIO%d TX=GPIO%d @ %d\n", PIN_RADAR_RX,
                PIN_RADAR_TX, RADAR_LD1125H_BAUD);
  Serial.printf("timing clear=%.1fs mov=%.1fs test_mode=%d (ESP NVS)\n",
                s_cfg.clear_s, s_cfg.mov_s, (int)s_cfg.test_mode);
}

bool radarLd1125hBeginQuick(void) {
  resetLiveAndLoadNvs();
  s_uart = &radarUart();
  s_uartNum = 1;
  s_rxPin = PIN_RADAR_RX;
  s_txPin = PIN_RADAR_TX;
  uartOpen(s_uart, s_rxPin, s_txPin);
  char buf[32];
  snprintf(buf, sizeof(buf), "test_mode=%d", s_cfg.test_mode ? 1 : 0);
  radarLd1125hSendCmd(buf);
  radarLd1125hSendCmd("get_all");
  pumpRadarMs(200);
  Serial.println("radar LD1125H quick start (UART open)");
  return true;
}

bool radarLd1125hBegin(void) {
  resetLiveAndLoadNvs();
  const bool ok = radarLd1125hCheck();
  if (ok) {
    char buf[32];
    snprintf(buf, sizeof(buf), "test_mode=%d", s_cfg.test_mode ? 1 : 0);
    radarLd1125hSendCmd(buf);
    pumpRadarMs(150);
    Serial.println("radar LD1125H ready");
  }
  return ok;
}

void radarLd1125hGetLive(RadarLd1125hLive *out) {
  if (out == nullptr) {
    return;
  }
  *out = s_live;

  const uint32_t now = millis();
  const uint32_t clearMs =
      static_cast<uint32_t>(s_cfg.clear_s * 1000.f + 0.5f);
  const uint32_t movMs = static_cast<uint32_t>(s_cfg.mov_s * 1000.f + 0.5f);

  if (s_live.mode == RADAR_LD1125H_MODE_NONE || s_live.last_ms == 0) {
    out->mode = RADAR_LD1125H_MODE_NONE;
    return;
  }

  if ((now - s_live.last_ms) > clearMs) {
    out->mode = RADAR_LD1125H_MODE_NONE;
    return;
  }

  if (s_live.mode == RADAR_LD1125H_MODE_OCC && s_lastMovMs != 0 &&
      (now - s_lastMovMs) < movMs) {
    out->mode = RADAR_LD1125H_MODE_MOV;
  }
}

void radarLd1125hGetConfig(RadarLd1125hConfig *out) {
  if (out == nullptr) {
    return;
  }
  *out = s_cfg;
}

void radarLd1125hRequestGetAll(void) { radarLd1125hSendCmd("get_all"); }

static void sendRadarCmdWait(const char *cmd, uint32_t waitMs) {
  radarLd1125hSendCmd(cmd);
  pumpRadarMs(waitMs);
}

void radarLd1125hApplyConfig(float rmax, float mth1, float mth2, float mth3,
                             float clear_s, float mov_s, bool test_mode,
                             bool saveModule) {
  s_cfg.rmax = clampf(rmax, 0.4f, 12.f);
  s_cfg.mth1 = clampf(mth1, 10.f, 600.f);
  s_cfg.mth2 = clampf(mth2, 10.f, 300.f);
  s_cfg.mth3 = clampf(mth3, 10.f, 200.f);
  s_cfg.clear_s = clampf(clear_s, 0.5f, 20.f);
  s_cfg.mov_s = clampf(mov_s, 0.5f, 10.f);
  s_cfg.test_mode = test_mode;
  s_cfg.valid = true;
  s_cfg.seq++;
  s_cfg.updated_ms = millis();
  s_cfgHoldUntilMs = millis() + 4000;
  saveEspLocalToNvs();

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
  snprintf(buf, sizeof(buf), "test_mode=%d", s_cfg.test_mode ? 1 : 0);
  sendRadarCmdWait(buf, 150);
  if (saveModule) {
    sendRadarCmdWait("save", 250);
  }
  Serial.printf(">> apply done preferMthMov=%d (Reload to verify)\n",
                (int)s_preferMthMov);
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
  } else if (strcmp(key, "test_mode") == 0) {
    s_cfg.test_mode = (value >= 0.5f);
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
      "mth1",     "mth2",     "mth3",     "rmax",    "test_mode",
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

static float parseTaggedFloat(const char *line, const char *tag) {
  const char *hit = strstr(line, tag);
  if (hit == nullptr) {
    return NAN;
  }
  hit += strlen(tag);
  while (*hit == ' ' || *hit == '\t') {
    ++hit;
  }
  if (*hit == '\0') {
    return NAN;
  }
  return strtof(hit, nullptr);
}

static void handleLine(char *line) {
  trimInPlace(line);
  if (line[0] == '\0') {
    return;
  }

  const bool moving = (strncmp(line, "mov", 3) == 0);
  const bool occ = (strncmp(line, "occ", 3) == 0);

  if (moving || occ) {
    float dist = parseTaggedFloat(line, "dis=");
    if (isnan(dist)) {
      const char *eq = strchr(line, '=');
      if (eq != nullptr && eq[1] != '\0') {
        dist = strtof(eq + 1, nullptr);
      }
    }
    if (!isnan(dist)) {
      const uint32_t now = millis();
      s_live.mode = moving ? RADAR_LD1125H_MODE_MOV : RADAR_LD1125H_MODE_OCC;
      s_live.distance_raw_m = dist;
      s_live.distance_m = dist;
      s_live.last_ms = now;
      const float strv = parseTaggedFloat(line, "str=");
      if (!isnan(strv)) {
        s_live.str = strv;
        s_live.has_str = true;
      } else if (!s_cfg.test_mode) {
        s_live.has_str = false;
        s_live.str = 0.f;
      }
      if (moving) {
        s_lastMovMs = now;
      }
      static uint32_t s_lastLogMs = 0;
      if ((now - s_lastLogMs) >= 500) {
        s_lastLogMs = now;
        if (s_live.has_str) {
          Serial.printf("RADAR %s %.2fm str=%.1f\n", moving ? "mov" : "occ",
                        dist, s_live.str);
        } else {
          Serial.printf("RADAR %s %.2fm\n", moving ? "mov" : "occ", dist);
        }
      }
      return;
    }
  }

  if (tryParseConfigLine(line)) {
    Serial.printf("RADAR cfg: %s\n", line);
  } else {
    Serial.printf("RADAR raw: %s\n", line);
  }
}

void radarLd1125hPoll(void) {
  if (s_uart == nullptr || !s_open) {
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

  // Idle heartbeat so the serial monitor shows the link is alive.
  static uint32_t s_lastIdleLogMs = 0;
  const uint32_t now = millis();
  if ((now - s_lastIdleLogMs) < 2000) {
    return;
  }
  const uint32_t clearMs =
      static_cast<uint32_t>(s_cfg.clear_s * 1000.f + 0.5f);
  const bool silent =
      (s_live.last_ms == 0) || ((now - s_live.last_ms) > clearMs);
  if (silent) {
    s_lastIdleLogMs = now;
    Serial.println("RADAR none");
  }
}

static const char *modeName(RadarLd1125hMode mode) {
  switch (mode) {
  case RADAR_LD1125H_MODE_MOV:
    return "mov";
  case RADAR_LD1125H_MODE_OCC:
    return "occ";
  default:
    return "none";
  }
}

int radarLd1125hFormatLiveJson(char *buf, size_t bufLen) {
  if (buf == nullptr || bufLen < 32) {
    return -1;
  }
  RadarLd1125hLive live;
  radarLd1125hGetLive(&live);
  const uint32_t age =
      (live.last_ms == 0) ? 0 : (millis() - live.last_ms);
  const bool ok = s_open && live.last_ms != 0 && age <= kLiveTimeoutMs;
  const char *name = ok ? modeName(live.mode) : "timeout";
  const RadarLd1125hMode modeOut =
      ok ? live.mode : RADAR_LD1125H_MODE_NONE;

  int n;
  if (live.has_str) {
    n = snprintf(buf, bufLen,
                 "{\"ok\":%s,\"device\":\"ld1125h\",\"age_ms\":%lu,"
                 "\"mode\":%u,\"status_name\":\"%s\",\"distance_m\":%.3f,"
                 "\"str\":%.1f,\"test_mode\":%s}",
                 ok ? "true" : "false", (unsigned long)age, (unsigned)modeOut,
                 name, live.distance_m, live.str,
                 s_cfg.test_mode ? "true" : "false");
  } else {
    n = snprintf(buf, bufLen,
                 "{\"ok\":%s,\"device\":\"ld1125h\",\"age_ms\":%lu,"
                 "\"mode\":%u,\"status_name\":\"%s\",\"distance_m\":%.3f,"
                 "\"str\":null,\"test_mode\":%s}",
                 ok ? "true" : "false", (unsigned long)age, (unsigned)modeOut,
                 name, live.distance_m, s_cfg.test_mode ? "true" : "false");
  }
  if (n < 0 || (size_t)n >= bufLen) {
    return -1;
  }
  return n;
}

int radarLd1125hFormatConfigJson(char *buf, size_t bufLen) {
  if (buf == nullptr || bufLen < 32) {
    return -1;
  }
  RadarLd1125hConfig cfg;
  radarLd1125hGetConfig(&cfg);
  const int n = snprintf(
      buf, bufLen,
      "{\"ok\":true,\"device\":\"ld1125h\",\"valid\":%s,\"rmax\":%.2f,"
      "\"mth1\":%.0f,\"mth2\":%.0f,\"mth3\":%.0f,\"clear_s\":%.1f,"
      "\"mov_s\":%.1f,\"test_mode\":%s}",
      cfg.valid ? "true" : "false", cfg.rmax, cfg.mth1, cfg.mth2, cfg.mth3,
      cfg.clear_s, cfg.mov_s, cfg.test_mode ? "true" : "false");
  if (n < 0 || (size_t)n >= bufLen) {
    return -1;
  }
  return n;
}
