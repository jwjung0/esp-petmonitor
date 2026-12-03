#include "radar_push.h"

#include "backend_config.h"
#include "radar_sensor.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kNvsNs = "radpush";
static const char *kService = "petmonitor"; // browse _petmonitor._tcp (local fallback)
static const char *kProto = "tcp";
static const char *kInstanceWanted = "petmonitor";
static const uint16_t kDefaultPort = (uint16_t)PETMONITOR_BACKEND_PORT;
static const uint32_t kPushIntervalMs = 250;
static const uint32_t kBackoffMinMs = 500;
static const uint32_t kBackoffMaxMs = 8000;

static Preferences s_prefs;
static WiFiClient s_client;

static char s_token[64] = {0};
// Fixed target: dotted IPv4 only (no DNS / no .local).
static char s_fixedIp[16] = {0};
static uint16_t s_fixedPort = 0;

static IPAddress s_ip;
static uint16_t s_port = kDefaultPort;
static bool s_haveTarget = false;
static bool s_fromCache = false;

static bool s_connected = false;
static uint32_t s_nextPushMs = 0;
static uint32_t s_nextConnectMs = 0;
static uint32_t s_backoffMs = kBackoffMinMs;
static bool s_forceBrowse = false;

static const char *modeStr(RadarMode m) {
  switch (m) {
  case RADAR_MODE_MOV:
    return "mov";
  case RADAR_MODE_OCC:
    return "occ";
  default:
    return "none";
  }
}

static bool applyFixedIp(const char *ipStr, uint16_t port) {
  IPAddress tip;
  if (ipStr == nullptr || ipStr[0] == '\0' || !tip.fromString(ipStr)) {
    return false;
  }
  snprintf(s_fixedIp, sizeof(s_fixedIp), "%u.%u.%u.%u", tip[0], tip[1], tip[2],
           tip[3]);
  s_fixedPort = (port != 0) ? port : kDefaultPort;
  s_ip = tip;
  s_port = s_fixedPort;
  s_haveTarget = true;
  s_fromCache = false;
  s_forceBrowse = false;
  return true;
}

static bool applyCompileTimeFixed(void) {
  const char *builtIn = PETMONITOR_BACKEND_IP;
  if (builtIn == nullptr || builtIn[0] == '\0') {
    return false;
  }
  return applyFixedIp(builtIn, kDefaultPort);
}

static void loadFromNvs(void) {
  s_token[0] = '\0';
  s_fixedIp[0] = '\0';
  s_fixedPort = 0;
  s_haveTarget = false;
  s_fromCache = false;
  s_ip = IPAddress();
  s_port = kDefaultPort;

  if (!s_prefs.begin(kNvsNs, true)) {
    (void)applyCompileTimeFixed();
    return;
  }
  String tok = s_prefs.getString("push_token", "");
  String mip = s_prefs.getString("manual_ip", "");
  const uint16_t mport = (uint16_t)s_prefs.getUShort("manual_port", 0);
  String cip = s_prefs.getString("cache_ip", "");
  const uint16_t cport = (uint16_t)s_prefs.getUShort("cache_port", kDefaultPort);
  s_prefs.end();

  if (tok.length() > 0 && tok.length() < (int)sizeof(s_token)) {
    strncpy(s_token, tok.c_str(), sizeof(s_token) - 1);
    s_token[sizeof(s_token) - 1] = '\0';
  }

  // 1) NVS fixed IP (serial backend_url=)
  if (mip.length() > 0 &&
      applyFixedIp(mip.c_str(), (mport != 0) ? mport : kDefaultPort)) {
    Serial.printf("radar_push: fixed NVS %s:%u\n", s_fixedIp, (unsigned)s_port);
    return;
  }

  // 2) Compile-time fixed IP
  if (applyCompileTimeFixed()) {
    Serial.printf("radar_push: fixed build %s:%u\n", s_fixedIp, (unsigned)s_port);
    return;
  }

#if PETMONITOR_MDNS_FALLBACK
  // 3) Local-only: last mDNS cache
  if (cip.length() > 0 && s_ip.fromString(cip.c_str()) && (uint32_t)s_ip != 0) {
    s_port = (cport != 0) ? cport : kDefaultPort;
    s_haveTarget = true;
    s_fromCache = true;
    Serial.printf("radar_push: NVS mDNS cache %u.%u.%u.%u:%u\n", s_ip[0], s_ip[1],
                  s_ip[2], s_ip[3], (unsigned)s_port);
  }
#else
  (void)cip;
  (void)cport;
#endif
}

static void saveTokenToNvs(void) {
  if (!s_prefs.begin(kNvsNs, false)) {
    return;
  }
  s_prefs.putString("push_token", s_token);
  s_prefs.end();
}

static void saveFixedToNvs(void) {
  if (!s_prefs.begin(kNvsNs, false)) {
    return;
  }
  s_prefs.putString("manual_ip", s_fixedIp);
  s_prefs.putUShort("manual_port", s_fixedPort);
  s_prefs.putString("push_token", s_token);
  s_prefs.end();
}

static void saveCacheToNvs(void) {
  if (!s_haveTarget || (uint32_t)s_ip == 0) {
    return;
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%u.%u.%u.%u", s_ip[0], s_ip[1], s_ip[2], s_ip[3]);
  if (!s_prefs.begin(kNvsNs, false)) {
    return;
  }
  s_prefs.putString("cache_ip", buf);
  s_prefs.putUShort("cache_port", s_port);
  s_prefs.end();
}

static void closeConn(void) {
  if (s_client.connected()) {
    s_client.stop();
  }
  s_connected = false;
}

static bool hasFixedTarget(void) { return s_fixedIp[0] != '\0'; }

static void scheduleReconnect(bool allowBrowse) {
  closeConn();
#if PETMONITOR_MDNS_FALLBACK
  if (allowBrowse && !hasFixedTarget()) {
    s_forceBrowse = true;
  }
#else
  (void)allowBrowse;
#endif
  s_nextConnectMs = millis() + s_backoffMs;
  if (s_backoffMs < kBackoffMaxMs) {
    s_backoffMs *= 2;
    if (s_backoffMs > kBackoffMaxMs) {
      s_backoffMs = kBackoffMaxMs;
    }
  }
}

static bool writeChunk(const char *data, size_t len) {
  char hdr[16];
  const int n = snprintf(hdr, sizeof(hdr), "%X\r\n", (unsigned)len);
  if (n <= 0) {
    return false;
  }
  if (s_client.write((const uint8_t *)hdr, (size_t)n) != (size_t)n) {
    return false;
  }
  if (len > 0) {
    if (s_client.write((const uint8_t *)data, len) != len) {
      return false;
    }
  }
  if (s_client.write((const uint8_t *)"\r\n", 2) != 2) {
    return false;
  }
  return true;
}

#if PETMONITOR_MDNS_FALLBACK
// Local Docker only — prod uses a fixed LAN IP.
static bool browsePetmonitor(void) {
  Serial.printf("radar_push: browse _%s._%s (local fallback)…\n", kService,
                kProto);
  const int n = MDNS.queryService(kService, kProto);
  if (n <= 0) {
    Serial.println("radar_push: no _petmonitor._tcp services");
    return false;
  }

  int chosen = -1;
  for (int i = 0; i < n; ++i) {
    String inst = MDNS.instanceName(i);
    Serial.printf("  [%d] %s @ %s:%u\n", i, inst.c_str(),
                  MDNS.address(i).toString().c_str(),
                  (unsigned)MDNS.port(i));
    if (inst.equalsIgnoreCase(kInstanceWanted)) {
      chosen = i;
      break;
    }
  }
  if (chosen < 0) {
    chosen = 0;
  }

  IPAddress addr = MDNS.address(chosen);
  const uint16_t port = MDNS.port(chosen);
  if ((uint32_t)addr == 0 || port == 0) {
    Serial.println("radar_push: browse result invalid");
    return false;
  }

  s_ip = addr;
  s_port = port;
  s_haveTarget = true;
  s_fromCache = false;
  s_forceBrowse = false;
  saveCacheToNvs();
  Serial.printf("radar_push: discovered %u.%u.%u.%u:%u\n", s_ip[0], s_ip[1],
                s_ip[2], s_ip[3], (unsigned)s_port);
  return true;
}
#endif

static bool ensureTarget(void) {
  if (hasFixedTarget()) {
    if (!s_ip.fromString(s_fixedIp)) {
      return false;
    }
    s_port = (s_fixedPort != 0) ? s_fixedPort : kDefaultPort;
    s_haveTarget = true;
    return true;
  }

#if PETMONITOR_MDNS_FALLBACK
  if (s_forceBrowse || !s_haveTarget) {
    return browsePetmonitor();
  }
  return s_haveTarget;
#else
  Serial.println("radar_push: no fixed backend IP — set backend_url= or "
                 "PETMONITOR_BACKEND_IP");
  return false;
#endif
}

static bool openConn(void) {
  closeConn();
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }
  if (!ensureTarget()) {
    return false;
  }

  s_client.setTimeout(5);
  Serial.printf("radar_push: connect %u.%u.%u.%u:%u%s\n", s_ip[0], s_ip[1],
                s_ip[2], s_ip[3], (unsigned)s_port,
                hasFixedTarget() ? " (fixed)" : (s_fromCache ? " (cache)" : ""));
  if (!s_client.connect(s_ip, s_port)) {
    Serial.println("radar_push: connect failed");
#if PETMONITOR_MDNS_FALLBACK
    if (!hasFixedTarget()) {
      s_forceBrowse = true;
      s_haveTarget = false;
    }
#endif
    return false;
  }

  char hostHdr[32];
  snprintf(hostHdr, sizeof(hostHdr), "%u.%u.%u.%u:%u", s_ip[0], s_ip[1], s_ip[2],
           s_ip[3], (unsigned)s_port);

  char req[384];
  int n = snprintf(req, sizeof(req),
                   "POST /api/radar/ingest HTTP/1.1\r\n"
                   "Host: %s\r\n"
                   "Content-Type: text/event-stream\r\n"
                   "Transfer-Encoding: chunked\r\n"
                   "Connection: keep-alive\r\n",
                   hostHdr);
  if (n <= 0 || n >= (int)sizeof(req)) {
    closeConn();
    return false;
  }
  if (s_token[0] != '\0') {
    const int m = snprintf(req + n, sizeof(req) - (size_t)n,
                           "X-Petcam-Token: %s\r\n", s_token);
    if (m <= 0 || n + m >= (int)sizeof(req)) {
      closeConn();
      return false;
    }
    n += m;
  }
  if (n + 2 >= (int)sizeof(req)) {
    closeConn();
    return false;
  }
  req[n++] = '\r';
  req[n++] = '\n';
  req[n] = '\0';

  if (s_client.write((const uint8_t *)req, (size_t)n) != (size_t)n) {
    Serial.println("radar_push: header write failed");
    closeConn();
    return false;
  }

  s_connected = true;
  s_fromCache = false;
  s_backoffMs = kBackoffMinMs;
  s_nextPushMs = 0;
  if (!hasFixedTarget()) {
    saveCacheToNvs();
  }
  Serial.println("radar_push: ingest stream open");
  return true;
}

static void drainServer(void) {
  while (s_client.available() > 0) {
    (void)s_client.read();
  }
}

static bool pushOnce(void) {
  RadarLive live;
  radarSensorGetLive(&live);
  const uint32_t age =
      (live.last_ms == 0) ? 0 : (millis() - live.last_ms);

  char frame[64];
  const int flen =
      snprintf(frame, sizeof(frame), "data: %s,%.2f,%lu\n\n", modeStr(live.mode),
               live.distance_raw_m, (unsigned long)age);
  if (flen <= 0 || flen >= (int)sizeof(frame)) {
    return false;
  }
  return writeChunk(frame, (size_t)flen);
}

void radarPushBegin(void) {
  loadFromNvs();
  s_connected = false;
  s_nextConnectMs = 0;
  s_backoffMs = kBackoffMinMs;
#if PETMONITOR_MDNS_FALLBACK
  s_forceBrowse = !s_haveTarget;
#else
  s_forceBrowse = false;
#endif
  if (hasFixedTarget()) {
    Serial.printf("radar_push: ready → fixed %s:%u\n", s_fixedIp,
                  (unsigned)s_fixedPort);
  } else {
#if PETMONITOR_MDNS_FALLBACK
    Serial.println("radar_push: ready → mDNS fallback (set backend_url= for prod)");
#else
    Serial.println("radar_push: ready → waiting for backend_url= / PETMONITOR_BACKEND_IP");
#endif
  }
}

void radarPushSetBackendUrl(const char *url) {
  s_fixedIp[0] = '\0';
  s_fixedPort = 0;
  if (url == nullptr || url[0] == '\0') {
    if (s_prefs.begin(kNvsNs, false)) {
      s_prefs.remove("manual_ip");
      s_prefs.remove("manual_port");
      s_prefs.end();
    }
    if (applyCompileTimeFixed()) {
      Serial.printf("radar_push: cleared NVS → build fixed %s:%u\n", s_fixedIp,
                    (unsigned)s_port);
      scheduleReconnect(false);
    } else {
      s_haveTarget = false;
#if PETMONITOR_MDNS_FALLBACK
      s_forceBrowse = true;
      scheduleReconnect(true);
      Serial.println("radar_push: fixed cleared → mDNS fallback");
#else
      scheduleReconnect(false);
      Serial.println("radar_push: fixed cleared — set backend_url=");
#endif
    }
    s_backoffMs = kBackoffMinMs;
    s_nextConnectMs = 0;
    return;
  }

  const char *p = url;
  if (strncmp(p, "http://", 7) == 0) {
    p += 7;
  } else if (strncmp(p, "https://", 8) == 0) {
    Serial.println("radar_push: https not supported");
    return;
  }

  char host[64] = {0};
  uint16_t port = kDefaultPort;
  const char *slash = strchr(p, '/');
  const char *colon = strchr(p, ':');
  size_t hostLen = 0;
  if (colon != nullptr && (slash == nullptr || colon < slash)) {
    hostLen = (size_t)(colon - p);
    port = (uint16_t)atoi(colon + 1);
    if (port == 0) {
      port = kDefaultPort;
    }
  } else if (slash != nullptr) {
    hostLen = (size_t)(slash - p);
  } else {
    hostLen = strlen(p);
  }
  if (hostLen == 0 || hostLen >= sizeof(host)) {
    Serial.println("radar_push: bad backend url");
    return;
  }
  memcpy(host, p, hostLen);
  host[hostLen] = '\0';

  if (!applyFixedIp(host, port)) {
    Serial.println("radar_push: backend url must be dotted IPv4 (no DNS)");
    return;
  }

  saveFixedToNvs();
  scheduleReconnect(false);
  s_backoffMs = kBackoffMinMs;
  s_nextConnectMs = 0;
  Serial.printf("radar_push: fixed override %s:%u\n", s_fixedIp,
                (unsigned)s_port);
}

void radarPushSetToken(const char *token) {
  if (token == nullptr) {
    token = "";
  }
  strncpy(s_token, token, sizeof(s_token) - 1);
  s_token[sizeof(s_token) - 1] = '\0';
  size_t n = strlen(s_token);
  while (n > 0 && (s_token[n - 1] == ' ' || s_token[n - 1] == '\r' ||
                   s_token[n - 1] == '\n' || s_token[n - 1] == '\t')) {
    s_token[--n] = '\0';
  }
  saveTokenToNvs();
  scheduleReconnect(false);
  s_backoffMs = kBackoffMinMs;
  s_nextConnectMs = 0;
  Serial.printf("radar_push: token %s\n", s_token[0] ? "set" : "cleared");
}

void radarPushClear(void) {
  s_fixedIp[0] = '\0';
  s_fixedPort = 0;
  s_token[0] = '\0';
  s_haveTarget = false;
  s_fromCache = false;
  if (s_prefs.begin(kNvsNs, false)) {
    s_prefs.clear();
    s_prefs.end();
  }
  closeConn();
  s_backoffMs = kBackoffMinMs;
  s_nextConnectMs = 0;

  if (applyCompileTimeFixed()) {
    Serial.printf("radar_push: cleared → build fixed %s:%u\n", s_fixedIp,
                  (unsigned)s_port);
    scheduleReconnect(false);
    return;
  }

#if PETMONITOR_MDNS_FALLBACK
  s_forceBrowse = true;
  Serial.println("radar_push: cleared → mDNS fallback");
#else
  s_forceBrowse = false;
  Serial.println("radar_push: cleared — set backend_url=");
#endif
}

void radarPushPoll(void) {
  if (WiFi.status() != WL_CONNECTED) {
    if (s_connected) {
      closeConn();
    }
    return;
  }

  const uint32_t now = millis();

  if (!s_connected) {
    if ((int32_t)(now - s_nextConnectMs) < 0) {
      return;
    }
    if (!openConn()) {
      scheduleReconnect(true);
    }
    return;
  }

  if (!s_client.connected()) {
    Serial.println("radar_push: disconnected");
    scheduleReconnect(true);
    return;
  }

  drainServer();

  if ((int32_t)(now - s_nextPushMs) < 0) {
    return;
  }
  s_nextPushMs = now + kPushIntervalMs;

  if (!pushOnce()) {
    Serial.println("radar_push: write failed");
    scheduleReconnect(true);
  }
}
