#include "radar_ld2410c.h"

#include "board_pins.h"
#include "radar_uart.h"

#include <Arduino.h>
#include <HardwareSerial.h>
#include <driver/uart.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <string.h>

static HardwareSerial *s_uart = nullptr;

static const uint32_t kTimeoutMs = 3000;
static const size_t kRxCap = 512;

static uint8_t s_rx[kRxCap];
static size_t s_rxLen = 0;
static size_t s_rxBytes = 0;
static uint8_t s_rawDump[64];
static size_t s_rawDumpLen = 0;

static RadarLd2410cLive s_live = {};
static RadarLd2410cConfig s_cfg = {};
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_uartMu = nullptr;

static void uartMuInit(void) {
  if (s_uartMu == nullptr) {
    s_uartMu = xSemaphoreCreateMutex();
  }
}

static bool uartMuTake(uint32_t ms) {
  uartMuInit();
  if (s_uartMu == nullptr) {
    return false;
  }
  return xSemaphoreTake(s_uartMu, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void uartMuGive(void) {
  if (s_uartMu != nullptr) {
    xSemaphoreGive(s_uartMu);
  }
}

static const uint8_t kReportHdr[4] = {0xF4, 0xF3, 0xF2, 0xF1};
static const uint8_t kReportTail[4] = {0xF8, 0xF7, 0xF6, 0xF5};
static const uint8_t kCmdHdr[4] = {0xFD, 0xFC, 0xFB, 0xFA};
static const uint8_t kCmdTail[4] = {0x04, 0x03, 0x02, 0x01};

static void uartClose(void) {
  if (s_uart == nullptr) {
    return;
  }
  s_uart->end();
  delay(20);
}

static void uartOpen(void) {
  if (!uartMuTake(200)) {
    return;
  }
  s_uart = &radarUart();
  uartClose();
  s_uart->setRxBufferSize(2048);
  s_uart->begin(RADAR_UART_BAUD, SERIAL_8N1, PIN_RADAR_RX, PIN_RADAR_TX);
  delay(200);
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  s_rxLen = 0;
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  uartMuGive();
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
}

static void dropBytes(size_t n) {
  if (n >= s_rxLen) {
    s_rxLen = 0;
    return;
  }
  memmove(s_rx, s_rx + n, s_rxLen - n);
  s_rxLen -= n;
}

static void applyReportPayload(const uint8_t *p, size_t len) {
  // type(1) AA status move_cm(2) move_e still_cm(2) still_e detect_cm(2) ...
  // 55 00
  if (len < 13) {
    return;
  }
  const uint8_t type = p[0];
  if (p[1] != 0xAA) {
    return;
  }
  if (p[len - 2] != 0x55 || p[len - 1] != 0x00) {
    return;
  }

  const uint8_t status = p[2];
  const uint16_t moving_cm = (uint16_t)p[3] | ((uint16_t)p[4] << 8);
  const uint8_t moving_energy = p[5];
  const uint16_t stationary_cm = (uint16_t)p[6] | ((uint16_t)p[7] << 8);
  const uint8_t stationary_energy = p[8];
  const uint16_t detect_cm = (uint16_t)p[9] | ((uint16_t)p[10] << 8);

  const bool eng = (type == 0x01);
  uint8_t mg[RADAR_LD2410C_GATES] = {0};
  uint8_t sg[RADAR_LD2410C_GATES] = {0};
  uint8_t light = 0;
  uint8_t out = 0;

  if (eng) {
    // After detect_cm: max_move_gate, max_still_gate, 9 move, 9 still, light, out
    // bytes used before eng block: 11 (type..detect), after: 2 (55 00)
    // eng needs 2 + 9 + 9 + 2 = 22 → total len >= 11+22+2 = 35
    if (len >= 35) {
      // p[11], p[12] = max gates (ignored for live)
      memcpy(mg, p + 13, RADAR_LD2410C_GATES);
      memcpy(sg, p + 13 + RADAR_LD2410C_GATES, RADAR_LD2410C_GATES);
      const size_t lightAt = 13 + RADAR_LD2410C_GATES * 2;
      if (lightAt + 1 < len - 2) {
        light = p[lightAt];
        out = p[lightAt + 1];
      }
    }
  }

  portENTER_CRITICAL(&s_lock);
  s_live.ok = true;
  s_live.status = status;
  s_live.moving_cm = moving_cm;
  s_live.moving_energy = moving_energy;
  s_live.stationary_cm = stationary_cm;
  s_live.stationary_energy = stationary_energy;
  s_live.detect_cm = detect_cm;
  memcpy(s_live.moving_gates, mg, sizeof(mg));
  memcpy(s_live.stationary_gates, sg, sizeof(sg));
  s_live.light = light;
  s_live.out = out;
  s_live.engineering = eng;
  s_live.last_ms = millis();
  s_live.frame_count++;
  if (eng) {
    s_cfg.engineering = true;
  }
  portEXIT_CRITICAL(&s_lock);

  static uint32_t s_lastLogMs = 0;
  const uint32_t now = millis();
  if ((now - s_lastLogMs) >= 500) {
    s_lastLogMs = now;
    Serial.printf("RADAR %s mov=%ucm/%u still=%ucm/%u det=%u\n",
                  radarLd2410cStatusName(status), (unsigned)moving_cm,
                  (unsigned)moving_energy, (unsigned)stationary_cm,
                  (unsigned)stationary_energy, (unsigned)detect_cm);
  }
}

// ACK capture (filled while draining RX).
static uint8_t s_ackPayload[128];
static size_t s_ackLen = 0;
static uint16_t s_ackCmd = 0;
static bool s_ackReady = false;

static bool tryConsumeOneFrameFixed(void) {
  // Find earliest of report/cmd headers.
  size_t reportAt = 0;
  size_t cmdAt = 0;
  bool hasReport = false;
  bool hasCmd = false;

  for (size_t i = 0; i + 4 <= s_rxLen; ++i) {
    if (!hasReport && memcmp(s_rx + i, kReportHdr, 4) == 0) {
      reportAt = i;
      hasReport = true;
    }
    if (!hasCmd && memcmp(s_rx + i, kCmdHdr, 4) == 0) {
      cmdAt = i;
      hasCmd = true;
    }
    if (hasReport && hasCmd) {
      break;
    }
  }

  if (!hasReport && !hasCmd) {
    if (s_rxLen > 3) {
      memmove(s_rx, s_rx + (s_rxLen - 3), 3);
      s_rxLen = 3;
    }
    return false;
  }

  const bool useCmd = hasCmd && (!hasReport || cmdAt <= reportAt);
  const size_t hdrAt = useCmd ? cmdAt : reportAt;
  const uint8_t *tail = useCmd ? kCmdTail : kReportTail;

  if (hdrAt > 0) {
    dropBytes(hdrAt);
  }
  if (s_rxLen < 6) {
    return false;
  }

  const uint16_t plen = (uint16_t)s_rx[4] | ((uint16_t)s_rx[5] << 8);
  const size_t total = 4 + 2 + (size_t)plen + 4;
  if (plen > 400 || total > kRxCap) {
    dropBytes(1);
    return true;
  }
  if (s_rxLen < total) {
    return false;
  }
  if (memcmp(s_rx + 6 + plen, tail, 4) != 0) {
    dropBytes(1);
    return true;
  }

  const uint8_t *payload = s_rx + 6;
  if (useCmd) {
    if (plen >= 2) {
      s_ackCmd = (uint16_t)payload[0] | ((uint16_t)payload[1] << 8);
      s_ackLen = plen < sizeof(s_ackPayload) ? plen : sizeof(s_ackPayload);
      memcpy(s_ackPayload, payload, s_ackLen);
      s_ackReady = true;
    }
  } else {
    applyReportPayload(payload, plen);
  }

  dropBytes(total);
  return true;
}

static void drainRx(void) {
  if (s_uart == nullptr) {
    return;
  }
  // loop() and the HTTP config handler both read this UART.
  if (!uartMuTake(20)) {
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
    if (s_rxLen < kRxCap) {
      s_rx[s_rxLen++] = static_cast<uint8_t>(c);
    } else {
      // Overflow: drop oldest half.
      memmove(s_rx, s_rx + kRxCap / 2, kRxCap - kRxCap / 2);
      s_rxLen = kRxCap - kRxCap / 2;
      s_rx[s_rxLen++] = static_cast<uint8_t>(c);
    }
  }
  while (tryConsumeOneFrameFixed()) {
  }
  uartMuGive();
}

void radarLd2410cPoll(void) { drainRx(); }

static bool sendRaw(const uint8_t *data, size_t len) {
  if (s_uart == nullptr || data == nullptr || len == 0) {
    return false;
  }
  if (!uartMuTake(100)) {
    return false;
  }
  const size_t n = s_uart->write(data, len);
  s_uart->flush();
  uartMuGive();
  return n == len;
}

static void flushRx(void) {
  if (s_uart == nullptr) {
    return;
  }
  if (!uartMuTake(50)) {
    return;
  }
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  s_rxLen = 0;
  s_ackReady = false;
  uartMuGive();
}

static bool sendCmd(uint16_t cmd, const uint8_t *value, size_t valueLen,
                    uint8_t *ackOut, size_t *ackOutLen, uint32_t waitMs) {
  uint8_t frame[96];
  const uint16_t inner = (uint16_t)(2 + valueLen);
  if (4 + 2 + inner + 4 > sizeof(frame)) {
    return false;
  }
  size_t o = 0;
  memcpy(frame + o, kCmdHdr, 4);
  o += 4;
  frame[o++] = (uint8_t)(inner & 0xFF);
  frame[o++] = (uint8_t)((inner >> 8) & 0xFF);
  frame[o++] = (uint8_t)(cmd & 0xFF);
  frame[o++] = (uint8_t)((cmd >> 8) & 0xFF);
  if (valueLen > 0 && value != nullptr) {
    memcpy(frame + o, value, valueLen);
    o += valueLen;
  }
  memcpy(frame + o, kCmdTail, 4);
  o += 4;

  s_ackReady = false;
  s_ackLen = 0;
  if (!sendRaw(frame, o)) {
    return false;
  }

  const uint16_t expectAck = (uint16_t)(cmd | 0x0100);
  const uint32_t t0 = millis();
  while ((millis() - t0) < waitMs) {
    drainRx();
    if (s_ackReady && s_ackCmd == expectAck) {
      if (ackOut != nullptr && ackOutLen != nullptr) {
        const size_t n =
            s_ackLen < *ackOutLen ? s_ackLen : *ackOutLen;
        memcpy(ackOut, s_ackPayload, n);
        *ackOutLen = n;
      }
      s_ackReady = false;
      return true;
    }
    delay(1);
  }
  return false;
}

static bool ackStatusOk(const uint8_t *ack, size_t len) {
  // payload: cmd_lo cmd_hi status_lo status_hi ...
  return len >= 4 && ack[2] == 0x00 && ack[3] == 0x00;
}

static bool endConfig(void);

static bool enableConfigOnce(void) {
  const uint8_t val[2] = {0x01, 0x00};
  uint8_t ack[16];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x00FF, val, sizeof(val), ack, &ackLen, 800)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

// A missed restart leaves the module in config mode, and a second enable
// then gets no ACK. Leave the session and enter it again.
static bool enableConfig(void) {
  if (enableConfigOnce()) {
    return true;
  }
  (void)endConfig();
  return enableConfigOnce();
}

static bool endConfig(void) {
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x00FE, nullptr, 0, ack, &ackLen, 500)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool enableEngineering(void) {
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x0062, nullptr, 0, ack, &ackLen, 500)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool disableEngineering(void) {
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x0063, nullptr, 0, ack, &ackLen, 500)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool readParamsLocked(void) {
  uint8_t ack[64];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x0061, nullptr, 0, ack, &ackLen, 800)) {
    return false;
  }
  // cmd(2) status(2) AA maxN maxMov maxStill movSens[9] stillSens[9] unocc(2)
  if (ackLen < 4 + 1 + 3 + RADAR_LD2410C_GATES * 2 + 2 || !ackStatusOk(ack, ackLen)) {
    return false;
  }
  if (ack[4] != 0xAA) {
    return false;
  }
  s_cfg.max_gate = ack[5];
  s_cfg.max_moving_gate = ack[6];
  s_cfg.max_stationary_gate = ack[7];
  memcpy(s_cfg.moving_sensitivity, ack + 8, RADAR_LD2410C_GATES);
  memcpy(s_cfg.stationary_sensitivity, ack + 8 + RADAR_LD2410C_GATES,
         RADAR_LD2410C_GATES);
  const size_t uAt = 8 + RADAR_LD2410C_GATES * 2;
  s_cfg.unoccupied_s =
      (uint16_t)ack[uAt] | ((uint16_t)ack[uAt + 1] << 8);
  s_cfg.valid = true;
  s_cfg.updated_ms = millis();
  return true;
}

static bool readResolutionLocked(void) {
  uint8_t ack[16];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x00AB, nullptr, 0, ack, &ackLen, 500)) {
    return false;
  }
  if (ackLen < 6 || !ackStatusOk(ack, ackLen)) {
    return false;
  }
  const uint16_t idx = (uint16_t)ack[4] | ((uint16_t)ack[5] << 8);
  s_cfg.resolution_m = (idx == 0x0001) ? 0.2f : 0.75f;
  return true;
}

static bool setMaxGatesLocked(uint8_t maxMov, uint8_t maxStill,
                              uint16_t unocc) {
  uint8_t val[18];
  // word 0x0000 + u32 maxMov, word 0x0001 + u32 maxStill, word 0x0002 + u32 unocc
  size_t o = 0;
  val[o++] = 0x00;
  val[o++] = 0x00;
  val[o++] = maxMov;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0x01;
  val[o++] = 0x00;
  val[o++] = maxStill;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0x02;
  val[o++] = 0x00;
  val[o++] = (uint8_t)(unocc & 0xFF);
  val[o++] = (uint8_t)((unocc >> 8) & 0xFF);
  val[o++] = 0;
  val[o++] = 0;
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x0060, val, o, ack, &ackLen, 800)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool setGateSensitivityLocked(uint16_t gate, uint8_t movSens,
                                     uint8_t stillSens) {
  uint8_t val[18];
  size_t o = 0;
  val[o++] = 0x00;
  val[o++] = 0x00;
  val[o++] = (uint8_t)(gate & 0xFF);
  val[o++] = (uint8_t)((gate >> 8) & 0xFF);
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0x01;
  val[o++] = 0x00;
  val[o++] = movSens;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0x02;
  val[o++] = 0x00;
  val[o++] = stillSens;
  val[o++] = 0;
  val[o++] = 0;
  val[o++] = 0;
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x0064, val, o, ack, &ackLen, 800)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool setResolutionLocked(float resolution_m) {
  uint8_t val[2];
  if (resolution_m < 0.4f) {
    val[0] = 0x01; // 0.2 m
    val[1] = 0x00;
  } else {
    val[0] = 0x00; // 0.75 m
    val[1] = 0x00;
  }
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x00AA, val, 2, ack, &ackLen, 800)) {
    return false;
  }
  return ackStatusOk(ack, ackLen);
}

static bool enableConfigAfterRestart(void) {
  // Boot ignores config commands until the module is reporting again.
  for (int attempt = 0; attempt < 4; ++attempt) {
    if (enableConfig()) {
      return true;
    }
    delay(400);
  }
  return false;
}

static bool restartLocked(void) {
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  // ACK, then the module reboots. Keep the UART open: closing it drops the
  // boot traffic and the next enable-config gets no reply.
  (void)sendCmd(0x00A3, nullptr, 0, ack, &ackLen, 500);
  delay(1500);
  flushRx();
  return true;
}

static bool uartLoopbackOk(void) {
  if (uart_set_loop_back(UART_NUM_1, true) != ESP_OK) {
    Serial.println("loopback enable fail UART1");
    return false;
  }
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_rxLen = 0;
  const char *msg = "LB\n";
  s_uart->write(msg);
  s_uart->flush();
  const uint32_t t0 = millis();
  while ((millis() - t0) < 50) {
    drainRx();
    delay(1);
  }
  uart_set_loop_back(UART_NUM_1, false);
  const bool ok = (s_rxBytes >= 3);
  Serial.printf("UART1 internal loopback: %s (%u B)\n", ok ? "OK" : "FAIL",
                (unsigned)s_rxBytes);
  printRawDump();
  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_rxLen = 0;
  while (s_uart->available() > 0) {
    (void)s_uart->read();
  }
  return ok;
}

const char *radarLd2410cStatusName(uint8_t status) {
  switch (status) {
  case 0:
    return "none";
  case 1:
    return "moving";
  case 2:
    return "stationary";
  case 3:
    return "both";
  case 4:
    return "noise_running";
  case 5:
    return "noise_ok";
  case 6:
    return "noise_fail";
  default:
    return "unknown";
  }
}

void radarLd2410cGetLive(RadarLd2410cLive *out) {
  if (out == nullptr) {
    return;
  }
  portENTER_CRITICAL(&s_lock);
  *out = s_live;
  portEXIT_CRITICAL(&s_lock);

  const uint32_t now = millis();
  if (out->last_ms == 0 || (now - out->last_ms) > kTimeoutMs) {
    out->ok = false;
  }
}

void radarLd2410cGetConfig(RadarLd2410cConfig *out) {
  if (out == nullptr) {
    return;
  }
  *out = s_cfg;
}

bool radarLd2410cReadConfig(void) {
  if (!enableConfig()) {
    Serial.println("radar: enable config failed");
    return false;
  }
  const bool params = readParamsLocked();
  const bool reso = readResolutionLocked();
  (void)endConfig();
  if (!params) {
    Serial.println("radar: read params failed");
  }
  if (!reso) {
    Serial.println("radar: read resolution failed");
  }
  return params;
}

bool radarLd2410cApplyConfig(uint8_t max_moving_gate, uint8_t max_stationary_gate,
                             uint16_t unoccupied_s,
                             const uint8_t moving_sens[RADAR_LD2410C_GATES],
                             const uint8_t stationary_sens[RADAR_LD2410C_GATES],
                             float resolution_m, bool set_resolution,
                             bool engineering, bool set_engineering,
                             char *err, size_t errLen) {
  auto setErr = [&](const char *m) {
    if (err != nullptr && errLen > 0) {
      snprintf(err, errLen, "%s", m);
    }
  };

  if (max_moving_gate < 1 || max_moving_gate > 8 ||
      max_stationary_gate < 1 || max_stationary_gate > 8) {
    setErr("gate out of range 1..8");
    return false;
  }

  if (!enableConfig()) {
    setErr("enable config failed");
    return false;
  }

  if (!setMaxGatesLocked(max_moving_gate, max_stationary_gate, unoccupied_s)) {
    (void)endConfig();
    setErr("set max gates failed");
    return false;
  }

  for (uint8_t g = 0; g < RADAR_LD2410C_GATES; ++g) {
    const uint8_t ms = moving_sens[g] > 100 ? 100 : moving_sens[g];
    const uint8_t ss = stationary_sens[g] > 100 ? 100 : stationary_sens[g];
    if (!setGateSensitivityLocked(g, ms, ss)) {
      (void)endConfig();
      setErr("set sensitivity failed");
      return false;
    }
  }

  if (set_resolution) {
    if (!setResolutionLocked(resolution_m)) {
      (void)endConfig();
      setErr("set resolution failed");
      return false;
    }
  }

  if (set_engineering) {
    const bool ok = engineering ? enableEngineering() : disableEngineering();
    if (!ok) {
      (void)endConfig();
      setErr("set engineering failed");
      return false;
    }
    s_cfg.engineering = engineering;
  }

  (void)endConfig();

  if (set_resolution) {
    if (!enableConfig()) {
      setErr("enable config before restart failed");
      return false;
    }
    (void)restartLocked();
    if (!enableConfigAfterRestart()) {
      (void)endConfig();
      setErr("enable config after restart failed");
      return false;
    }
    if (!enableEngineering()) {
      (void)endConfig();
      setErr("eng mode after restart failed");
      return false;
    }
    s_cfg.engineering = true;
    (void)readParamsLocked();
    (void)readResolutionLocked();
    (void)endConfig();
  } else {
    (void)radarLd2410cReadConfig();
  }

  if (err != nullptr && errLen > 0) {
    err[0] = '\0';
  }
  return true;
}

bool radarLd2410cRestart(void) {
  if (!enableConfig()) {
    return false;
  }
  (void)restartLocked();
  if (!enableConfigAfterRestart()) {
    (void)endConfig();
    Serial.println("radar: enable config after restart failed");
    return false;
  }
  (void)enableEngineering();
  s_cfg.engineering = true;
  (void)readParamsLocked();
  (void)readResolutionLocked();
  (void)endConfig();
  return true;
}

bool radarLd2410cStartNoiseCal(char *err, size_t errLen) {
  auto setErr = [&](const char *m) {
    if (err != nullptr && errLen > 0) {
      snprintf(err, errLen, "%s", m);
    }
  };
  if (!enableConfig()) {
    setErr("enable config failed");
    return false;
  }
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  if (!sendCmd(0x000B, nullptr, 0, ack, &ackLen, 800) ||
      !ackStatusOk(ack, ackLen)) {
    (void)endConfig();
    setErr("start noise cal failed");
    return false;
  }
  (void)endConfig();
  if (err != nullptr && errLen > 0) {
    err[0] = '\0';
  }
  return true;
}

bool radarLd2410cPollNoiseCal(uint16_t *state_out) {
  if (!enableConfig()) {
    return false;
  }
  uint8_t ack[8];
  size_t ackLen = sizeof(ack);
  const bool ok = sendCmd(0x001B, nullptr, 0, ack, &ackLen, 500);
  (void)endConfig();
  if (!ok || ackLen < 6 || !ackStatusOk(ack, ackLen)) {
    return false;
  }
  const uint16_t st = (uint16_t)ack[4] | ((uint16_t)ack[5] << 8);
  if (state_out != nullptr) {
    *state_out = st;
  }
  // 0 idle, 1 in progress, 2 completed
  return st == 0x0002 || st == 0x0000;
}

bool radarLd2410cCheck(void) {
  Serial.println("==== radar check start (LD2410C) ====");
  Serial.printf("expect: radar TX->GPIO%d  radar RX->GPIO%d  VCC=5V GND  baud=%d\n",
                PIN_RADAR_RX, PIN_RADAR_TX, RADAR_UART_BAUD);

  uartOpen();
  if (!uartLoopbackOk()) {
    Serial.println("radar check FAIL: ESP UART1 loopback broken");
  }

  s_rxBytes = 0;
  s_rawDumpLen = 0;
  s_rxLen = 0;
  const uint32_t t0 = millis();
  uint32_t framesBefore = s_live.frame_count;
  while ((millis() - t0) < 1500) {
    drainRx();
    delay(1);
  }
  printRawDump();

  const bool found =
      (s_live.frame_count > framesBefore) || (s_rxBytes > 0);
  if (found) {
    Serial.printf("radar check PASS (%u bytes, frames=%lu)\n",
                  (unsigned)s_rxBytes, (unsigned long)s_live.frame_count);
  } else {
    Serial.println("radar check FAIL: no bytes from LD2410C");
    Serial.println("  1) LD2410C VCC must be 5V");
    Serial.println("  2) Common GND ESP <-> radar");
    Serial.printf("  3) Radar TX -> ESP GPIO%d (URX)\n", PIN_RADAR_RX);
    Serial.printf("  4) Radar RX -> ESP GPIO%d (UTX)\n", PIN_RADAR_TX);
    Serial.println("  5) Baud 256000 — factory default");
  }
  Serial.println("==== radar check end ====");
  return found;
}

void radarLd2410cEnd(void) {
  if (uartMuTake(500)) {
    uartClose();
    uartMuGive();
  } else {
    uartClose();
  }
  memset(&s_live, 0, sizeof(s_live));
  s_rxLen = 0;
}

bool radarLd2410cBeginQuick(void) {
  memset(&s_live, 0, sizeof(s_live));
  memset(&s_cfg, 0, sizeof(s_cfg));
  s_cfg.resolution_m = 0.75f;
  s_rxLen = 0;

  Serial.printf("radar LD2410C UART1 RX=GPIO%d TX=GPIO%d @ %d (quick)\n",
                PIN_RADAR_RX, PIN_RADAR_TX, RADAR_UART_BAUD);
  uartOpen();
  if (enableConfig()) {
    if (enableEngineering()) {
      s_cfg.engineering = true;
    }
    (void)readParamsLocked();
    (void)readResolutionLocked();
    (void)endConfig();
  } else {
    Serial.println("radar: quick start — config mode not ready yet");
  }
  Serial.println("radar LD2410C quick start (UART open)");
  return true;
}

bool radarLd2410cBegin(void) {
  memset(&s_live, 0, sizeof(s_live));
  memset(&s_cfg, 0, sizeof(s_cfg));
  s_cfg.resolution_m = 0.75f;
  s_rxLen = 0;

  Serial.printf("radar LD2410C UART1 RX=GPIO%d TX=GPIO%d @ %d\n", PIN_RADAR_RX,
                PIN_RADAR_TX, RADAR_UART_BAUD);
  uartOpen();
  (void)radarLd2410cCheck();

  if (!enableConfig()) {
    Serial.println("radar: boot enable config failed");
    return false;
  }
  if (!enableEngineering()) {
    Serial.println("radar: boot engineering mode failed");
  } else {
    s_cfg.engineering = true;
    Serial.println("radar: engineering mode ON");
  }
  (void)readParamsLocked();
  (void)readResolutionLocked();
  (void)endConfig();

  if (s_cfg.valid) {
    Serial.printf("radar cfg maxMov=%u maxStill=%u unocc=%us reso=%.2fm\n",
                  (unsigned)s_cfg.max_moving_gate,
                  (unsigned)s_cfg.max_stationary_gate,
                  (unsigned)s_cfg.unoccupied_s, s_cfg.resolution_m);
  }
  Serial.println("radar LD2410C ready");
  return true;
}

static int appendGates(char *buf, size_t bufLen, int o, const char *key,
                       const uint8_t *gates) {
  int n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0,
                   "\"%s\":[", key);
  if (n < 0) {
    return -1;
  }
  o += n;
  for (int i = 0; i < RADAR_LD2410C_GATES; ++i) {
    n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0, "%s%u",
                 i ? "," : "", (unsigned)gates[i]);
    if (n < 0) {
      return -1;
    }
    o += n;
  }
  n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0, "]");
  if (n < 0) {
    return -1;
  }
  return o + n;
}

int radarLd2410cFormatLiveJson(char *buf, size_t bufLen) {
  if (buf == nullptr || bufLen < 32) {
    return -1;
  }
  RadarLd2410cLive live;
  radarLd2410cGetLive(&live);
  const uint32_t age =
      (live.last_ms == 0) ? 0 : (millis() - live.last_ms);
  const char *statusName =
      live.ok ? radarLd2410cStatusName(live.status) : "timeout";

  int o = snprintf(
      buf, bufLen,
      "{\"ok\":%s,\"device\":\"ld2410c\",\"age_ms\":%lu,\"status\":%u,"
      "\"status_name\":\"%s\",\"moving_cm\":%u,\"moving_energy\":%u,"
      "\"stationary_cm\":%u,\"stationary_energy\":%u,\"detect_cm\":%u,",
      live.ok ? "true" : "false", (unsigned long)age, (unsigned)live.status,
      statusName, (unsigned)live.moving_cm, (unsigned)live.moving_energy,
      (unsigned)live.stationary_cm, (unsigned)live.stationary_energy,
      (unsigned)live.detect_cm);
  if (o < 0) {
    return -1;
  }
  o = appendGates(buf, bufLen, o, "moving_gates", live.moving_gates);
  if (o < 0) {
    return -1;
  }
  int n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0, ",");
  if (n < 0) {
    return -1;
  }
  o += n;
  o = appendGates(buf, bufLen, o, "stationary_gates", live.stationary_gates);
  if (o < 0) {
    return -1;
  }
  n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0,
               ",\"light\":%u,\"out\":%u,\"resolution_m\":%.2f,"
               "\"engineering\":%s,\"frames\":%lu}",
               (unsigned)live.light, (unsigned)live.out, s_cfg.resolution_m,
               live.engineering ? "true" : "false",
               (unsigned long)live.frame_count);
  if (n < 0) {
    return -1;
  }
  o += n;
  if ((size_t)o >= bufLen) {
    return -1;
  }
  return o;
}

int radarLd2410cFormatConfigJson(char *buf, size_t bufLen) {
  if (buf == nullptr || bufLen < 32) {
    return -1;
  }
  RadarLd2410cConfig cfg;
  radarLd2410cGetConfig(&cfg);

  int o = snprintf(
      buf, bufLen,
      "{\"ok\":%s,\"device\":\"ld2410c\",\"valid\":%s,\"max_gate\":%u,"
      "\"max_moving_gate\":%u,\"max_stationary_gate\":%u,\"unoccupied_s\":%u,"
      "\"resolution_m\":%.2f,\"engineering\":%s,",
      "true", cfg.valid ? "true" : "false", (unsigned)cfg.max_gate,
      (unsigned)cfg.max_moving_gate, (unsigned)cfg.max_stationary_gate,
      (unsigned)cfg.unoccupied_s, cfg.resolution_m,
      cfg.engineering ? "true" : "false");
  if (o < 0) {
    return -1;
  }
  o = appendGates(buf, bufLen, o, "moving_sensitivity", cfg.moving_sensitivity);
  if (o < 0) {
    return -1;
  }
  int n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0, ",");
  if (n < 0) {
    return -1;
  }
  o += n;
  o = appendGates(buf, bufLen, o, "stationary_sensitivity",
                  cfg.stationary_sensitivity);
  if (o < 0) {
    return -1;
  }
  n = snprintf(buf + o, bufLen > (size_t)o ? bufLen - (size_t)o : 0, "}");
  if (n < 0) {
    return -1;
  }
  o += n;
  if ((size_t)o >= bufLen) {
    return -1;
  }
  return o;
}
