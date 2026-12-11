#include "wifi_http.h"

#include "camera_cam.h"
#include "dog_detect.h"
#include "radar_ld1125h.h"
#include "radar_ld2410c.h"
#include "radar_select.h"
#include "speaker.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <arpa/inet.h>
#include <cJSON.h>
#include <errno.h>
#include <esp_camera.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_wifi_types.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <img_converters.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const char *kMdnsHost = "petmonitor";
static const char *kNvsNs = "wifi";
// Gap between association attempts while there is no IP. Long enough for a
// full-channel scan plus DHCP, short enough that a failed attempt is retried.
static const uint32_t kWifiRetryMs = 10000;
static const uint32_t kWifiRssiLogMs = 30000;
static constexpr size_t kWifiStrMax = 64;
static constexpr uint16_t kStreamPort = 81;
static constexpr uint16_t kLivePort = 82;

static Preferences s_prefs;
static httpd_handle_t s_httpd = nullptr;
static bool s_started = false;
static bool s_mdnsStarted = false;
static bool s_httpStarted = false;
static bool s_wifiEventsHooked = false;
static char s_ssid[kWifiStrMax] = {0};
static char s_pass[kWifiStrMax] = {0};
static uint32_t s_lastWifiAttemptMs = 0;
static uint32_t s_lastRssiLogMs = 0;
static uint32_t s_connectedSinceMs = 0;
static int8_t s_lastRssi = 0;
static int8_t s_hbRssi = 0;
static bool s_haveHbRssi = false;
static wl_status_t s_lastWifiStatus = WL_IDLE_STATUS;
static volatile uint8_t s_lastDisconnectReason = 0;
static volatile bool s_haveDisconnectReason = false;
// 0 = not in a connect attempt. ensureWifi() keeps kicking until GOT_IP.
static uint32_t s_attemptMs = 0;
static bool s_staReady = false;

static constexpr size_t kWifiLogLines = 48;
static constexpr size_t kWifiLogText = 160;
struct WifiLogLine {
  uint32_t seq;
  uint32_t ms;
  char text[kWifiLogText];
};
static WifiLogLine s_wifiLog[kWifiLogLines];
static size_t s_wifiLogHead = 0;
static size_t s_wifiLogCount = 0;
static uint32_t s_wifiLogSeq = 0;
static portMUX_TYPE s_wifiLogMux = portMUX_INITIALIZER_UNLOCKED;

static void wifiLog(const char *fmt, ...) {
  char line[kWifiLogText];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  size_t n = strlen(line);
  while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
    line[--n] = '\0';
  }
  Serial.println(line);

  portENTER_CRITICAL(&s_wifiLogMux);
  WifiLogLine &slot = s_wifiLog[s_wifiLogHead];
  slot.seq = ++s_wifiLogSeq;
  slot.ms = millis();
  memcpy(slot.text, line, sizeof(slot.text));
  slot.text[kWifiLogText - 1] = '\0';
  s_wifiLogHead = (s_wifiLogHead + 1) % kWifiLogLines;
  if (s_wifiLogCount < kWifiLogLines) {
    ++s_wifiLogCount;
  }
  portEXIT_CRITICAL(&s_wifiLogMux);
}

static size_t jsonEscapeAppend(char *dst, size_t dstLen, size_t pos,
                               const char *src) {
  if (dst == nullptr || dstLen == 0 || pos >= dstLen) {
    return pos;
  }
  for (const char *p = src; *p; ++p) {
    const char c = *p;
    const char *esc = nullptr;
    char hex[7];
    if (c == '"' || c == '\\') {
      if (pos + 2 >= dstLen) {
        break;
      }
      dst[pos++] = '\\';
      dst[pos++] = c;
      continue;
    }
    if (c == '\n') {
      esc = "\\n";
    } else if (c == '\r') {
      esc = "\\r";
    } else if (c == '\t') {
      esc = "\\t";
    } else if ((uint8_t)c < 0x20) {
      snprintf(hex, sizeof(hex), "\\u%04x", (unsigned)(uint8_t)c);
      esc = hex;
    }
    if (esc != nullptr) {
      const size_t el = strlen(esc);
      if (pos + el >= dstLen) {
        break;
      }
      memcpy(dst + pos, esc, el);
      pos += el;
      continue;
    }
    if (pos + 1 >= dstLen) {
      break;
    }
    dst[pos++] = c;
  }
  dst[pos] = '\0';
  return pos;
}

#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE =
    "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

extern const uint8_t web_index_html_start[] asm("_binary_web_index_html_start");
extern const uint8_t web_index_html_end[] asm("_binary_web_index_html_end");
extern const uint8_t web_ld2410c_html_start[] asm("_binary_web_ld2410c_html_start");
extern const uint8_t web_ld2410c_html_end[] asm("_binary_web_ld2410c_html_end");
extern const uint8_t web_ld1125h_html_start[] asm("_binary_web_ld1125h_html_start");
extern const uint8_t web_ld1125h_html_end[] asm("_binary_web_ld1125h_html_end");

static void loadWifiCredsFromNvs(void) {
  s_ssid[0] = '\0';
  s_pass[0] = '\0';
  if (!s_prefs.begin(kNvsNs, true)) {
    wifiLog("WiFi NVS open failed");
    return;
  }
  const String ssid = s_prefs.getString("ssid", "");
  const String pass = s_prefs.getString("pass", "");
  s_prefs.end();
  if (ssid.length() == 0 || ssid.length() >= kWifiStrMax) {
    wifiLog("WiFi NVS empty ssid_len=%u", (unsigned)ssid.length());
    return;
  }
  strncpy(s_ssid, ssid.c_str(), kWifiStrMax - 1);
  s_ssid[kWifiStrMax - 1] = '\0';
  if (pass.length() < kWifiStrMax) {
    strncpy(s_pass, pass.c_str(), kWifiStrMax - 1);
    s_pass[kWifiStrMax - 1] = '\0';
  }
  wifiLog("WiFi NVS ssid=\"%s\" pass_len=%u", s_ssid, (unsigned)strlen(s_pass));
}

static bool saveWifiCredsToNvs(const char *ssid, const char *pass) {
  if (ssid == nullptr || ssid[0] == '\0' || strlen(ssid) >= kWifiStrMax) {
    return false;
  }
  if (pass == nullptr) {
    pass = "";
  }
  if (strlen(pass) >= kWifiStrMax) {
    return false;
  }
  if (!s_prefs.begin(kNvsNs, false)) {
    return false;
  }
  const bool ok =
      s_prefs.putString("ssid", ssid) && s_prefs.putString("pass", pass);
  s_prefs.end();
  if (ok) {
    strncpy(s_ssid, ssid, kWifiStrMax - 1);
    s_ssid[kWifiStrMax - 1] = '\0';
    strncpy(s_pass, pass, kWifiStrMax - 1);
    s_pass[kWifiStrMax - 1] = '\0';
  }
  return ok;
}

static void clearWifiCredsNvs(void) {
  if (s_prefs.begin(kNvsNs, false)) {
    s_prefs.clear();
    s_prefs.end();
  }
  s_ssid[0] = '\0';
  s_pass[0] = '\0';
}

static bool queryGet(httpd_req_t *req, const char *key, char *out,
                     size_t outLen) {
  if (outLen == 0) {
    return false;
  }
  out[0] = '\0';
  const size_t qlen = httpd_req_get_url_query_len(req) + 1;
  if (qlen <= 1) {
    return false;
  }
  char *q = (char *)malloc(qlen);
  if (q == nullptr) {
    return false;
  }
  if (httpd_req_get_url_query_str(req, q, qlen) != ESP_OK) {
    free(q);
    return false;
  }
  const bool ok = httpd_query_key_value(q, key, out, outLen) == ESP_OK;
  free(q);
  return ok;
}

static void stopMdns(void) {
  if (s_mdnsStarted) {
    MDNS.end();
    s_mdnsStarted = false;
  }
}

static void setJsonHeaders(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

// Append wifi_rssi into the radar live JSON object (before final '}').
static int formatLiveWithRssi(char *buf, size_t bufLen) {
  const int n = radarSelectFormatLiveJson(buf, bufLen);
  if (n < 2 || (size_t)n >= bufLen || buf[n - 1] != '}') {
    return n;
  }
  int written;
  if (WiFi.status() == WL_CONNECTED) {
    written = snprintf(buf + n - 1, bufLen - (size_t)(n - 1),
                       ",\"wifi_rssi\":%d}", (int)WiFi.RSSI());
  } else {
    written = snprintf(buf + n - 1, bufLen - (size_t)(n - 1),
                       ",\"wifi_rssi\":null}");
  }
  if (written < 0) {
    return -1;
  }
  const size_t total = (size_t)(n - 1) + (size_t)written;
  if (total >= bufLen) {
    return -1;
  }
  return (int)total;
}

static esp_err_t handleLive(httpd_req_t *req) {
  char buf[800];
  const int n = formatLiveWithRssi(buf, sizeof(buf));
  setJsonHeaders(req);
  if (n < 0) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"format\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  return httpd_resp_send(req, buf, n);
}

static esp_err_t sendDeviceJson(httpd_req_t *req) {
  char buf[96];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"type\":\"%s\"}",
           radarSelectTypeName(radarSelectGetType()));
  setJsonHeaders(req);
  return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleRadarDeviceGet(httpd_req_t *req) {
  return sendDeviceJson(req);
}

static esp_err_t handleRadarDevicePost(httpd_req_t *req) {
  const size_t len = req->content_len;
  if (len == 0 || len > 256) {
    setJsonHeaders(req);
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"bad body\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  char *body = (char *)malloc(len + 1);
  if (body == nullptr) {
    setJsonHeaders(req);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"oom\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  int received = 0;
  while (received < (int)len) {
    const int r = httpd_req_recv(req, body + received, len - (size_t)received);
    if (r <= 0) {
      free(body);
      setJsonHeaders(req);
      httpd_resp_set_status(req, "400 Bad Request");
      return httpd_resp_send(req, "{\"ok\":false,\"err\":\"recv\"}",
                             HTTPD_RESP_USE_STRLEN);
    }
    received += r;
  }
  body[len] = '\0';

  cJSON *root = cJSON_Parse(body);
  free(body);
  setJsonHeaders(req);
  if (root == nullptr) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"json\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "type");
  RadarType type = RADAR_TYPE_LD1125H;
  bool parsed = false;
  if (cJSON_IsString(it) && it->valuestring != nullptr) {
    parsed = radarSelectParseType(it->valuestring, &type);
  }
  cJSON_Delete(root);
  if (!parsed) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(
        req, "{\"ok\":false,\"err\":\"type must be ld1125h or ld2410c\"}",
        HTTPD_RESP_USE_STRLEN);
  }
  if (!radarSelectSetType(type)) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"switch failed\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  return sendDeviceJson(req);
}

static esp_err_t handleRadar(httpd_req_t *req) {
  return handleLive(req);
}

// One snapshot. The held-open feed is the :82 task. A loop here runs on the
// only port-80 server task, so log polls never get answered and a 5s send
// timeout (ESP_ERR_HTTPD_RESP_SEND / 45062) closes the stream.
static esp_err_t handleRadarSse(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, "live stream is on port 82\n",
                         HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleWifiLogs(httpd_req_t *req) {
  char afterBuf[16] = {0};
  uint32_t after = 0;
  if (queryGet(req, "after", afterBuf, sizeof(afterBuf))) {
    after = (uint32_t)strtoul(afterBuf, nullptr, 10);
  }

  // Keep stack small (httpd task is ~8 KB) — one line + heap JSON buffer.
  size_t count = 0;
  size_t head = 0;
  uint32_t latestSeq = 0;
  portENTER_CRITICAL(&s_wifiLogMux);
  count = s_wifiLogCount;
  head = s_wifiLogHead;
  latestSeq = s_wifiLogSeq;
  portEXIT_CRITICAL(&s_wifiLogMux);

  const size_t bufLen = 10 * 1024;
  char *buf = (char *)malloc(bufLen);
  if (buf == nullptr) {
    setJsonHeaders(req);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"oom\"}",
                           HTTPD_RESP_USE_STRLEN);
  }

  size_t pos = 0;
  int n = snprintf(buf, bufLen, "{\"ok\":true,\"seq\":%u,\"lines\":[",
                   (unsigned)latestSeq);
  if (n < 0) {
    free(buf);
    setJsonHeaders(req);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"format\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  pos = (size_t)n;
  bool first = true;
  WifiLogLine line;
  for (size_t i = 0; i < count; ++i) {
    const size_t idx = (head + kWifiLogLines - count + i) % kWifiLogLines;
    portENTER_CRITICAL(&s_wifiLogMux);
    line = s_wifiLog[idx];
    portEXIT_CRITICAL(&s_wifiLogMux);
    if (line.seq <= after) {
      continue;
    }
    if (pos + 32 >= bufLen) {
      break;
    }
    if (!first) {
      buf[pos++] = ',';
    }
    first = false;
    n = snprintf(buf + pos, bufLen - pos, "{\"seq\":%u,\"ms\":%u,\"text\":\"",
                 (unsigned)line.seq, (unsigned)line.ms);
    if (n < 0 || (size_t)n >= bufLen - pos) {
      break;
    }
    pos += (size_t)n;
    pos = jsonEscapeAppend(buf, bufLen - 3, pos, line.text);
    if (pos + 2 >= bufLen) {
      break;
    }
    buf[pos++] = '"';
    buf[pos++] = '}';
    buf[pos] = '\0';
  }
  if (pos + 3 < bufLen) {
    buf[pos++] = ']';
    buf[pos++] = '}';
    buf[pos] = '\0';
  }

  setJsonHeaders(req);
  const esp_err_t res = httpd_resp_send(req, buf, (ssize_t)pos);
  free(buf);
  return res;
}

static esp_err_t handleRadarConfigGet(httpd_req_t *req) {
  (void)radarSelectReadConfig();
  char buf[768];
  const int n = radarSelectFormatConfigJson(buf, sizeof(buf));
  setJsonHeaders(req);
  if (n < 0) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"format\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  return httpd_resp_send(req, buf, n);
}

static bool jsonGetU8Array(cJSON *obj, const char *key, uint8_t *out,
                           size_t n) {
  cJSON *arr = cJSON_GetObjectItemCaseSensitive(obj, key);
  if (!cJSON_IsArray(arr) || (size_t)cJSON_GetArraySize(arr) < n) {
    return false;
  }
  for (size_t i = 0; i < n; ++i) {
    cJSON *it = cJSON_GetArrayItem(arr, (int)i);
    if (!cJSON_IsNumber(it)) {
      return false;
    }
    int v = it->valueint;
    if (v < 0) {
      v = 0;
    }
    if (v > 100) {
      v = 100;
    }
    out[i] = (uint8_t)v;
  }
  return true;
}

static esp_err_t handleRadarConfigPostLd1125h(httpd_req_t *req, cJSON *root) {
  RadarLd1125hConfig cur;
  radarLd1125hGetConfig(&cur);

  float rmax = cur.rmax > 0.01f ? cur.rmax : 6.f;
  float mth1 = cur.mth1 > 0.01f ? cur.mth1 : 60.f;
  float mth2 = cur.mth2 > 0.01f ? cur.mth2 : 30.f;
  float mth3 = cur.mth3 > 0.01f ? cur.mth3 : 20.f;
  float clear_s = cur.clear_s > 0.01f ? cur.clear_s : 5.f;
  float mov_s = cur.mov_s > 0.01f ? cur.mov_s : 1.f;
  bool test_mode = cur.test_mode;
  bool saveModule = false;

  cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "rmax");
  if (cJSON_IsNumber(it)) {
    rmax = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "mth1");
  if (cJSON_IsNumber(it)) {
    mth1 = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "mth2");
  if (cJSON_IsNumber(it)) {
    mth2 = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "mth3");
  if (cJSON_IsNumber(it)) {
    mth3 = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "clear_s");
  if (cJSON_IsNumber(it)) {
    clear_s = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "mov_s");
  if (cJSON_IsNumber(it)) {
    mov_s = (float)it->valuedouble;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "test_mode");
  if (cJSON_IsBool(it)) {
    test_mode = cJSON_IsTrue(it);
  } else if (cJSON_IsNumber(it)) {
    test_mode = it->valueint != 0;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "save");
  if (cJSON_IsTrue(it) || (cJSON_IsNumber(it) && it->valueint != 0)) {
    saveModule = true;
  }
  cJSON_Delete(root);

  radarLd1125hApplyConfig(rmax, mth1, mth2, mth3, clear_s, mov_s, test_mode,
                          saveModule);

  char buf[384];
  const int n = radarLd1125hFormatConfigJson(buf, sizeof(buf));
  if (n < 0) {
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
  }
  return httpd_resp_send(req, buf, n);
}

static esp_err_t handleRadarConfigPostLd2410c(httpd_req_t *req, cJSON *root) {
  RadarLd2410cConfig cur;
  radarLd2410cGetConfig(&cur);
  if (!cur.valid) {
    (void)radarLd2410cReadConfig();
    radarLd2410cGetConfig(&cur);
  }

  uint8_t maxMov = cur.max_moving_gate ? cur.max_moving_gate : 8;
  uint8_t maxStill = cur.max_stationary_gate ? cur.max_stationary_gate : 8;
  uint16_t unocc = cur.unoccupied_s ? cur.unoccupied_s : 5;
  uint8_t movSens[RADAR_LD2410C_GATES];
  uint8_t stillSens[RADAR_LD2410C_GATES];
  memcpy(movSens, cur.moving_sensitivity, sizeof(movSens));
  memcpy(stillSens, cur.stationary_sensitivity, sizeof(stillSens));
  float reso = cur.resolution_m > 0.01f ? cur.resolution_m : 0.75f;
  bool setReso = false;
  bool eng = cur.engineering;
  bool setEng = false;
  bool doRestart = false;

  cJSON *it = cJSON_GetObjectItemCaseSensitive(root, "max_moving_gate");
  if (cJSON_IsNumber(it)) {
    maxMov = (uint8_t)it->valueint;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "max_stationary_gate");
  if (cJSON_IsNumber(it)) {
    maxStill = (uint8_t)it->valueint;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "unoccupied_s");
  if (cJSON_IsNumber(it)) {
    unocc = (uint16_t)it->valueint;
  }
  (void)jsonGetU8Array(root, "moving_sensitivity", movSens,
                       RADAR_LD2410C_GATES);
  (void)jsonGetU8Array(root, "stationary_sensitivity", stillSens,
                       RADAR_LD2410C_GATES);
  it = cJSON_GetObjectItemCaseSensitive(root, "resolution_m");
  if (cJSON_IsNumber(it)) {
    const float v = (float)it->valuedouble;
    if ((v > 0.15f && v < 0.3f) || (v > 0.6f && v < 0.9f)) {
      if (fabsf(v - reso) > 0.05f) {
        setReso = true;
      }
      reso = v;
    }
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "engineering");
  if (cJSON_IsBool(it)) {
    eng = cJSON_IsTrue(it);
    setEng = true;
  }
  it = cJSON_GetObjectItemCaseSensitive(root, "restart");
  if (cJSON_IsTrue(it)) {
    doRestart = true;
  }
  cJSON_Delete(root);

  char err[64] = {0};
  bool ok = radarLd2410cApplyConfig(maxMov, maxStill, unocc, movSens, stillSens,
                                    reso, setReso, eng, setEng, err,
                                    sizeof(err));
  if (ok && doRestart && !setReso) {
    ok = radarLd2410cRestart();
    if (!ok) {
      snprintf(err, sizeof(err), "restart failed");
    }
  }

  if (!ok) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"err\":\"%s\"}",
             err[0] ? err : "apply failed");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
  }

  char buf[768];
  const int n = radarLd2410cFormatConfigJson(buf, sizeof(buf));
  if (n < 0) {
    return httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
  }
  return httpd_resp_send(req, buf, n);
}

static esp_err_t handleRadarConfigPost(httpd_req_t *req) {
  const size_t len = req->content_len;
  if (len == 0 || len > 2048) {
    setJsonHeaders(req);
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"bad body\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  char *body = (char *)malloc(len + 1);
  if (body == nullptr) {
    setJsonHeaders(req);
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"oom\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  int received = 0;
  while (received < (int)len) {
    const int r = httpd_req_recv(req, body + received, len - (size_t)received);
    if (r <= 0) {
      free(body);
      setJsonHeaders(req);
      httpd_resp_set_status(req, "400 Bad Request");
      return httpd_resp_send(req, "{\"ok\":false,\"err\":\"recv\"}",
                             HTTPD_RESP_USE_STRLEN);
    }
    received += r;
  }
  body[len] = '\0';

  cJSON *root = cJSON_Parse(body);
  free(body);
  setJsonHeaders(req);
  if (root == nullptr) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"json\"}",
                           HTTPD_RESP_USE_STRLEN);
  }

  if (radarSelectGetType() == RADAR_TYPE_LD1125H) {
    return handleRadarConfigPostLd1125h(req, root);
  }
  return handleRadarConfigPostLd2410c(req, root);
}

static esp_err_t handleRadarNoise(httpd_req_t *req) {
  setJsonHeaders(req);
  if (radarSelectGetType() != RADAR_TYPE_LD2410C) {
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_send(
        req, "{\"ok\":false,\"err\":\"noise cal is LD2410C only\"}",
        HTTPD_RESP_USE_STRLEN);
  }
  char err[64] = {0};
  if (!radarLd2410cStartNoiseCal(err, sizeof(err))) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"err\":\"%s\"}",
             err[0] ? err : "noise cal failed");
    return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
  }
  // Poll until done or ~20 s.
  uint16_t st = 1;
  const uint32_t t0 = millis();
  while ((millis() - t0) < 20000) {
    radarSelectPoll();
    if (radarLd2410cPollNoiseCal(&st) && st == 0x0002) {
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  (void)radarLd2410cReadConfig();
  char buf[128];
  snprintf(buf, sizeof(buf), "{\"ok\":true,\"noise_state\":%u}",
           (unsigned)st);
  return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleWeb(httpd_req_t *req) {
  const size_t len =
      (size_t)(web_index_html_end - web_index_html_start);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(
      req, reinterpret_cast<const char *>(web_index_html_start), len);
}

static esp_err_t handleWebLd2410c(httpd_req_t *req) {
  const size_t len =
      (size_t)(web_ld2410c_html_end - web_ld2410c_html_start);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(
      req, reinterpret_cast<const char *>(web_ld2410c_html_start), len);
}

static esp_err_t handleWebLd1125h(httpd_req_t *req) {
  const size_t len =
      (size_t)(web_ld1125h_html_end - web_ld1125h_html_start);
  httpd_resp_set_type(req, "text/html");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(
      req, reinterpret_cast<const char *>(web_ld1125h_html_start), len);
}

static esp_err_t handleRoot(httpd_req_t *req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "/web");
  return httpd_resp_send(req, nullptr, 0);
}

static esp_err_t handleDetect(httpd_req_t *req) {
  char onBuf[8] = {0};
  if (!queryGet(req, "on", onBuf, sizeof(onBuf))) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"missing on\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  const bool enabled = (strcmp(onBuf, "1") == 0 || strcmp(onBuf, "true") == 0 ||
                        strcmp(onBuf, "TRUE") == 0 ||
                        strcmp(onBuf, "on") == 0 || strcmp(onBuf, "ON") == 0);
  dogDetectSetEnabled(enabled);
  char buf[64];
  const int n = snprintf(buf, sizeof(buf), "{\"ok\":true,\"detect_on\":%s}",
                         dogDetectEnabled() ? "true" : "false");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

struct StreamJpeg {
  uint8_t *buf;
  size_t len;
  bool owned;
};

// Camera pump publishes the latest JPEG. Listen accepts on :81; a separate
// client task sends MJPEG so a stalled TCP window cannot block accept().
static constexpr size_t kJpegCopyCap = 384 * 1024;
static uint8_t *s_jpegCopy = nullptr;
static uint8_t *s_grabBuf = nullptr;
static uint8_t *s_pubBuf = nullptr;
static uint8_t *s_sendBuf = nullptr;
static size_t s_pubLen = 0;
static volatile uint32_t s_pubSeq = 0;
static SemaphoreHandle_t s_pubMu = nullptr;
static SemaphoreHandle_t s_clientMu = nullptr;
static SemaphoreHandle_t s_clientWake = nullptr;
static TaskHandle_t s_streamPump = nullptr;
static TaskHandle_t s_streamListen = nullptr;
static TaskHandle_t s_streamClient = nullptr;
static int s_activeFd = -1;
static int s_pendingFd = -1;
static bool s_live = false; // true only after HTTP 200 headers are sent

static uint8_t *allocJpegBuf(size_t len) {
  uint8_t *p = static_cast<uint8_t *>(
      heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (p == nullptr) {
    p = static_cast<uint8_t *>(malloc(len));
  }
  return p;
}

static bool ensureJpegCopy(void) {
  if (s_jpegCopy == nullptr) {
    s_jpegCopy = allocJpegBuf(kJpegCopyCap);
  }
  if (s_grabBuf == nullptr) {
    s_grabBuf = allocJpegBuf(kJpegCopyCap);
  }
  if (s_pubBuf == nullptr) {
    s_pubBuf = allocJpegBuf(kJpegCopyCap);
  }
  if (s_sendBuf == nullptr) {
    s_sendBuf = allocJpegBuf(kJpegCopyCap);
  }
  if (s_pubMu == nullptr) {
    s_pubMu = xSemaphoreCreateMutex();
  }
  if (s_clientMu == nullptr) {
    s_clientMu = xSemaphoreCreateMutex();
  }
  if (s_clientWake == nullptr) {
    s_clientWake = xSemaphoreCreateBinary();
  }
  if (s_jpegCopy == nullptr || s_grabBuf == nullptr || s_pubBuf == nullptr ||
      s_sendBuf == nullptr || s_pubMu == nullptr || s_clientMu == nullptr ||
      s_clientWake == nullptr) {
    Serial.println("stream: jpeg copy alloc failed");
    return false;
  }
  return true;
}

static void publishGrab(size_t len) {
  if (s_pubMu == nullptr || len == 0 || len > kJpegCopyCap) {
    return;
  }
  if (xSemaphoreTake(s_pubMu, pdMS_TO_TICKS(100)) != pdTRUE) {
    return;
  }
  uint8_t *tmp = s_pubBuf;
  s_pubBuf = s_grabBuf;
  s_grabBuf = tmp;
  s_pubLen = len;
  s_pubSeq = s_pubSeq + 1;
  xSemaphoreGive(s_pubMu);
}

static void grabAndPublish(void) {
  cameraCamLock();
  camera_fb_t *fb = cameraCamFbGet();
  if (fb == nullptr) {
    cameraCamUnlock();
    return;
  }

  if (fb->format == PIXFORMAT_RGB565) {
    dogDetectDraw(fb);
    uint8_t *jpg = nullptr;
    size_t jpgLen = 0;
    const bool ok = frame2jpg(fb, 12, &jpg, &jpgLen);
    cameraCamFbReturn(fb);
    cameraCamUnlock();
    if (ok && jpg != nullptr && jpgLen > 0 && jpgLen <= kJpegCopyCap &&
        s_grabBuf != nullptr) {
      memcpy(s_grabBuf, jpg, jpgLen);
      publishGrab(jpgLen);
    }
    free(jpg);
    return;
  }

  size_t len = fb->len;
  bool ok = fb->format == PIXFORMAT_JPEG && fb->buf != nullptr && len >= 4 &&
            len <= kJpegCopyCap && s_grabBuf != nullptr && fb->buf[0] == 0xFF &&
            fb->buf[1] == 0xD8;
  if (ok) {
    // EOI is at the tail; search a short window so a truncated DMA buffer fails.
    const size_t searchFrom = len > 64 ? len - 64 : 2;
    size_t eoi = 0;
    for (size_t i = len - 1; i >= searchFrom; i--) {
      if (fb->buf[i - 1] == 0xFF && fb->buf[i] == 0xD9) {
        eoi = i + 1;
        break;
      }
      if (i == searchFrom) {
        break;
      }
    }
    if (eoi == 0) {
      ok = false;
    } else {
      len = eoi;
      memcpy(s_grabBuf, fb->buf, len);
    }
  }
  cameraCamFbReturn(fb);
  cameraCamUnlock();
  if (ok) {
    publishGrab(len);
  }
}

static void streamPumpTask(void * /*arg*/) {
  Serial.println("stream: pump start");
  while (true) {
    if (!cameraCamReady() || s_grabBuf == nullptr) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }
    grabAndPublish();
    vTaskDelay(pdMS_TO_TICKS(1));
  }
}

static bool copyPublished(uint8_t *dst, size_t dstCap, size_t *outLen,
                          uint32_t *inoutSeq);

static void startStreamPump(void) {
  if (s_streamPump != nullptr || !ensureJpegCopy()) {
    return;
  }
  const BaseType_t ok = xTaskCreatePinnedToCore(
      streamPumpTask, "stream_pump", 8192, nullptr, 5, &s_streamPump, 1);
  if (ok != pdPASS) {
    s_streamPump = nullptr;
    Serial.println("stream: pump task failed");
  }
}

static bool setNonBlock(int fd) {
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0) {
    return false;
  }
  return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool waitFd(int fd, bool write, int timeoutMs) {
  if (timeoutMs < 0) {
    timeoutMs = 0;
  }
  fd_set fds;
  FD_ZERO(&fds);
  FD_SET(fd, &fds);
  timeval tv = {};
  tv.tv_sec = timeoutMs / 1000;
  tv.tv_usec = (timeoutMs % 1000) * 1000;
  const int r = ::select(fd + 1, write ? nullptr : &fds, write ? &fds : nullptr,
                         nullptr, &tv);
  return r > 0;
}

enum class SendResult : uint8_t { Ok, Timeout, PeerDead };

static int s_lastSendErrno = 0;

static bool isSoftSendErrno(int err) {
  return err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS ||
         err == ENOBUFS || err == ENOMEM;
}

static bool isPeerDeadErrno(int err) {
  return err == EPIPE || err == ECONNRESET || err == ENOTCONN ||
         err == ECONNABORTED || err == EBADF;
}

// Hard wall-clock deadline per call.
// Timeout = no progress / buffer full (keep socket, caller retries same bytes).
// PeerDead = hard send errno only (EPIPE / reset / notconn / aborted / badf).
// *sentOut (optional) is bytes written even on Timeout / PeerDead.
static SendResult sendAll(int fd, const void *data, size_t len, int timeoutMs,
                          size_t *sentOut = nullptr) {
  const uint8_t *p = static_cast<const uint8_t *>(data);
  size_t left = len;
  size_t sent = 0;
  const int64_t deadlineUs =
      esp_timer_get_time() + static_cast<int64_t>(timeoutMs) * 1000;
  while (left > 0) {
    const int64_t nowUs = esp_timer_get_time();
    if (nowUs >= deadlineUs) {
      if (sentOut != nullptr) {
        *sentOut = sent;
      }
      return SendResult::Timeout;
    }
    const int n = ::send(fd, p, left, 0);
    if (n > 0) {
      p += static_cast<size_t>(n);
      left -= static_cast<size_t>(n);
      sent += static_cast<size_t>(n);
      continue;
    }
    // send() returning 0 or soft buffer errors: wait or drop, keep socket.
    if (n == 0 || (n < 0 && isSoftSendErrno(errno))) {
      const int remainMs = static_cast<int>((deadlineUs - nowUs) / 1000);
      if (!waitFd(fd, true, remainMs)) {
        if (sentOut != nullptr) {
          *sentOut = sent;
        }
        return SendResult::Timeout;
      }
      continue;
    }
    if (sentOut != nullptr) {
      *sentOut = sent;
    }
    s_lastSendErrno = (n < 0) ? errno : 0;
    if (n < 0 && isPeerDeadErrno(errno)) {
      return SendResult::PeerDead;
    }
    // Unknown errno — keep the socket; caller retries the same buffer.
    return SendResult::Timeout;
  }
  if (sentOut != nullptr) {
    *sentOut = sent;
  }
  return SendResult::Ok;
}

// Finish every byte of this buffer before the next multipart boundary.
// Timeout only pauses; 5s with no bytes written ends a half-open socket.
static SendResult sendPart(int fd, const void *data, size_t len,
                           int timeoutMs) {
  static constexpr int64_t kNoProgressUs = 5000000;
  const uint8_t *p = static_cast<const uint8_t *>(data);
  size_t left = len;
  int64_t lastProgressUs = esp_timer_get_time();
  while (left > 0) {
    size_t sent = 0;
    const SendResult r = sendAll(fd, p, left, timeoutMs, &sent);
    if (r == SendResult::PeerDead) {
      return SendResult::PeerDead;
    }
    if (sent > 0) {
      p += sent;
      left -= sent;
      lastProgressUs = esp_timer_get_time();
      continue;
    }
    if (esp_timer_get_time() - lastProgressUs >= kNoProgressUs) {
      s_lastSendErrno = ETIMEDOUT;
      return SendResult::PeerDead;
    }
    (void)waitFd(fd, true, timeoutMs);
  }
  return SendResult::Ok;
}

static bool readHttpRequest(int fd) {
  char buf[512];
  size_t n = 0;
  const int64_t deadlineUs = esp_timer_get_time() + 2000000;
  while (n < sizeof(buf) - 1) {
    const int64_t nowUs = esp_timer_get_time();
    if (nowUs >= deadlineUs) {
      return false;
    }
    const int r = ::recv(fd, buf + n, 1, 0);
    if (r > 0) {
      n += static_cast<size_t>(r);
      if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) {
        break;
      }
      continue;
    }
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int remainMs = static_cast<int>((deadlineUs - nowUs) / 1000);
      if (!waitFd(fd, false, remainMs)) {
        return false;
      }
      continue;
    }
    return false;
  }
  buf[n] = '\0';
  return strstr(buf, "GET ") != nullptr;
}

static void closeClient(int fd) {
  if (fd < 0) {
    return;
  }
  ::shutdown(fd, SHUT_RDWR);
  ::close(fd);
}

static void markServing(int fd) {
  if (s_clientMu == nullptr) {
    return;
  }
  if (xSemaphoreTake(s_clientMu, portMAX_DELAY) == pdTRUE) {
    s_activeFd = fd;
    s_live = false;
    xSemaphoreGive(s_clientMu);
  }
}

static void markLive(void) {
  if (s_clientMu == nullptr) {
    return;
  }
  if (xSemaphoreTake(s_clientMu, portMAX_DELAY) == pdTRUE) {
    s_live = true;
    xSemaphoreGive(s_clientMu);
  }
}

static void clearServing(int fd) {
  if (s_clientMu == nullptr) {
    return;
  }
  if (xSemaphoreTake(s_clientMu, portMAX_DELAY) == pdTRUE) {
    if (s_activeFd == fd) {
      s_activeFd = -1;
    }
    s_live = false;
    xSemaphoreGive(s_clientMu);
  }
}

static void serveStreamClient(int fd) {
  markServing(fd);

  if (!setNonBlock(fd)) {
    closeClient(fd);
    clearServing(fd);
    return;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  if (!readHttpRequest(fd)) {
    closeClient(fd);
    clearServing(fd);
    return;
  }

  // Wait for a JPEG before 200. Header-only replies make the backend flap.
  size_t len = 0;
  bool haveFrame = false;
  for (int i = 0; i < 40; i++) {
    if (copyPublished(s_sendBuf, kJpegCopyCap, &len, nullptr)) {
      haveFrame = true;
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (!haveFrame) {
    static const char kNoFrame[] = "HTTP/1.1 503 Service Unavailable\r\n"
                                   "Content-Type: text/plain\r\n"
                                   "Connection: close\r\n"
                                   "Content-Length: 12\r\n"
                                   "\r\n"
                                   "no frame yet";
    (void)sendAll(fd, kNoFrame, sizeof(kNoFrame) - 1, 1000);
    closeClient(fd);
    clearServing(fd);
    return;
  }

  // Hold the socket until a hard send errno. Finish each part before the next.
  static constexpr int kFrameSendTimeoutMs = 1000;
  static constexpr int kWaitWritableMs = 20;

  char hdr[256];
  char partBuf[64];
  const int hlen =
      snprintf(hdr, sizeof(hdr),
               "HTTP/1.1 200 OK\r\n"
               "Content-Type: %s\r\n"
               "Access-Control-Allow-Origin: *\r\n"
               "Cache-Control: no-store\r\n"
               "X-Framerate: %s\r\n"
               "Connection: close\r\n"
               "\r\n",
               STREAM_CONTENT_TYPE, cameraCamDetectMode() ? "10" : "30");
  if (hlen <= 0 ||
      sendPart(fd, hdr, static_cast<size_t>(hlen), kFrameSendTimeoutMs) !=
          SendResult::Ok) {
    Serial.printf("stream: header send failed errno=%d\n", s_lastSendErrno);
    closeClient(fd);
    clearServing(fd);
    return;
  }
  markLive();

  // JPEG ceiling 30 FPS; detect stays ~10 FPS (RGB565 + frame2jpg).
  static const int64_t kMinFrameDetectUs = 100000;
  static const int64_t kMinFrameJpegUs = 33333;
  int64_t lastFrameUs = esp_timer_get_time();
  uint32_t lastSeq = 0;

  while (true) {
    const int64_t minUs =
        cameraCamDetectMode() ? kMinFrameDetectUs : kMinFrameJpegUs;
    const int64_t nowUs = esp_timer_get_time();
    const int64_t waitUs = minUs - (nowUs - lastFrameUs);
    if (waitUs > 2000) {
      vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>((waitUs + 500) / 1000)));
    }

    uint32_t seq = lastSeq;
    if (!copyPublished(s_sendBuf, kJpegCopyCap, &len, &seq) ||
        seq == lastSeq) {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }
    lastSeq = seq;

    // Backpressure: wait briefly, then drop this frame — do NOT close.
    if (!waitFd(fd, true, kWaitWritableMs)) {
      continue;
    }

    const size_t ph =
        snprintf(partBuf, sizeof(partBuf), STREAM_PART, (unsigned)len);
    if (ph == 0 || ph >= sizeof(partBuf)) {
      continue;
    }

    // Finish every byte of this part. Only hard send errno ends the session.
    SendResult part =
        sendPart(fd, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY),
                 kFrameSendTimeoutMs);
    if (part == SendResult::PeerDead) {
      Serial.printf("stream: send peer dead errno=%d\n", s_lastSendErrno);
      break;
    }
    part = sendPart(fd, partBuf, ph, kFrameSendTimeoutMs);
    if (part == SendResult::PeerDead) {
      Serial.printf("stream: send peer dead errno=%d\n", s_lastSendErrno);
      break;
    }
    part = sendPart(fd, s_sendBuf, len, kFrameSendTimeoutMs);
    if (part == SendResult::PeerDead) {
      Serial.printf("stream: send peer dead errno=%d\n", s_lastSendErrno);
      break;
    }
    lastFrameUs = esp_timer_get_time();
  }
  closeClient(fd);
  clearServing(fd);
}

static void offerStreamClient(int clientFd) {
  if (s_clientMu == nullptr || s_clientWake == nullptr) {
    closeClient(clientFd);
    return;
  }
  int stalePending = -1;
  int active = -1;
  bool live = false;
  if (xSemaphoreTake(s_clientMu, pdMS_TO_TICKS(200)) != pdTRUE) {
    closeClient(clientFd);
    return;
  }
  // After 200: keep the live pull. Before 200: replace the handshake dial.
  live = s_live;
  if (live) {
    xSemaphoreGive(s_clientMu);
    closeClient(clientFd);
    return;
  }
  stalePending = s_pendingFd;
  s_pendingFd = clientFd;
  active = s_activeFd;
  xSemaphoreGive(s_clientMu);
  if (stalePending >= 0) {
    closeClient(stalePending);
  }
  if (active >= 0) {
    ::shutdown(active, SHUT_RDWR);
    Serial.println("stream: replace handshake");
  }
  xSemaphoreGive(s_clientWake);
}

static void streamClientTask(void * /*arg*/) {
  Serial.println("stream: client task start");
  while (true) {
    if (s_clientWake == nullptr || s_clientMu == nullptr) {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
    xSemaphoreTake(s_clientWake, portMAX_DELAY);

    int fd = -1;
    if (xSemaphoreTake(s_clientMu, portMAX_DELAY) == pdTRUE) {
      fd = s_pendingFd;
      s_pendingFd = -1;
      xSemaphoreGive(s_clientMu);
    }
    if (fd < 0) {
      continue;
    }

    Serial.println("stream: client connected");
    serveStreamClient(fd);
    Serial.println("stream: client closed");

    bool more = false;
    if (xSemaphoreTake(s_clientMu, portMAX_DELAY) == pdTRUE) {
      if (s_activeFd == fd) {
        s_activeFd = -1;
        s_live = false;
      }
      more = s_pendingFd >= 0;
      xSemaphoreGive(s_clientMu);
    }
    if (more) {
      xSemaphoreGive(s_clientWake);
    }
  }
}

static void streamListenTask(void * /*arg*/) {
  Serial.println("stream: listen task start");
  while (true) {
    const int listenFd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listenFd < 0) {
      Serial.printf("stream: socket failed errno=%d\n", errno);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    int yes = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kStreamPort);
    if (::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) <
        0) {
      Serial.printf("stream: bind :%u failed errno=%d\n", (unsigned)kStreamPort,
                    errno);
      ::close(listenFd);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (::listen(listenFd, 2) < 0) {
      Serial.printf("stream: listen failed errno=%d\n", errno);
      ::close(listenFd);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    (void)setNonBlock(listenFd);
    Serial.printf("stream: listening :%u\n", (unsigned)kStreamPort);

    while (true) {
      sockaddr_in clientAddr = {};
      socklen_t clientLen = sizeof(clientAddr);
      if (!waitFd(listenFd, false, 1000)) {
        continue;
      }
      const int clientFd = ::accept(
          listenFd, reinterpret_cast<sockaddr *>(&clientAddr), &clientLen);
      if (clientFd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          continue;
        }
        Serial.printf("stream: accept failed errno=%d\n", errno);
        break;
      }
      Serial.println("stream: accept");
      offerStreamClient(clientFd);
    }
    ::close(listenFd);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

static void startStreamListen(void) {
  if (!ensureJpegCopy()) {
    return;
  }
  if (s_streamClient == nullptr) {
    const BaseType_t ok = xTaskCreatePinnedToCore(
        streamClientTask, "stream_client", 8192, nullptr, 5, &s_streamClient,
        0);
    if (ok != pdPASS) {
      s_streamClient = nullptr;
      Serial.println("stream: client task failed");
      return;
    }
  }
  if (s_streamListen == nullptr) {
    const BaseType_t ok = xTaskCreatePinnedToCore(
        streamListenTask, "stream_listen", 4096, nullptr, 5, &s_streamListen,
        0);
    if (ok != pdPASS) {
      s_streamListen = nullptr;
      Serial.println("stream: listen task failed");
    }
  }
}

static bool copyPublished(uint8_t *dst, size_t dstCap, size_t *outLen,
                          uint32_t *inoutSeq) {
  if (s_pubMu == nullptr || dst == nullptr || outLen == nullptr) {
    return false;
  }
  if (xSemaphoreTake(s_pubMu, pdMS_TO_TICKS(50)) != pdTRUE) {
    return false;
  }
  if (inoutSeq != nullptr && *inoutSeq == s_pubSeq) {
    xSemaphoreGive(s_pubMu);
    return false;
  }
  const bool ok = s_pubLen > 0 && s_pubLen <= dstCap && s_pubBuf != nullptr;
  if (ok) {
    memcpy(dst, s_pubBuf, s_pubLen);
    *outLen = s_pubLen;
    if (inoutSeq != nullptr) {
      *inoutSeq = s_pubSeq;
    }
  }
  xSemaphoreGive(s_pubMu);
  return ok;
}

static bool takeStreamJpeg(StreamJpeg *out) {
  out->buf = nullptr;
  out->len = 0;
  out->owned = false;

  cameraCamLock();
  camera_fb_t *fb = cameraCamFbGet();
  if (fb == nullptr) {
    cameraCamUnlock();
    return false;
  }

  if (fb->format == PIXFORMAT_RGB565) {
    dogDetectDraw(fb);
    uint8_t *jpg = nullptr;
    size_t jpgLen = 0;
    const bool ok = frame2jpg(fb, 12, &jpg, &jpgLen);
    cameraCamFbReturn(fb);
    cameraCamUnlock();
    if (!ok || jpg == nullptr) {
      return false;
    }
    out->buf = jpg;
    out->len = jpgLen;
    out->owned = true;
    return true;
  }

  const size_t len = fb->len;
  if (s_jpegCopy == nullptr || fb->buf == nullptr || len == 0 ||
      len > kJpegCopyCap) {
    cameraCamFbReturn(fb);
    cameraCamUnlock();
    return false;
  }
  memcpy(s_jpegCopy, fb->buf, len);
  cameraCamFbReturn(fb);
  cameraCamUnlock();
  out->buf = s_jpegCopy;
  out->len = len;
  return true;
}

static void releaseStreamJpeg(StreamJpeg *j) {
  if (j == nullptr) {
    return;
  }
  if (j->owned && j->buf != nullptr) {
    free(j->buf);
  }
  j->buf = nullptr;
  j->len = 0;
  j->owned = false;
}

static esp_err_t handlePlay(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  char volBuf[8] = {0};
  if (queryGet(req, "vol", volBuf, sizeof(volBuf))) {
    speakerSetVolume(atoi(volBuf));
  }

  const SpeakerStatus st = speakerPlay();
  if (st == SPEAKER_BUSY) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"busy\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  if (st == SPEAKER_NO_FILE) {
    httpd_resp_set_status(req, "404 Not Found");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"no file\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  if (st != SPEAKER_STARTED) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"failed\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  char buf[48];
  const int n = snprintf(buf, sizeof(buf), "{\"ok\":true,\"vol\":%d}",
                         speakerGetVolume());
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

static esp_err_t handleVolume(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

  char volBuf[8] = {0};
  if (queryGet(req, "vol", volBuf, sizeof(volBuf))) {
    speakerSetVolume(atoi(volBuf));
  }

  char buf[48];
  const int n = snprintf(buf, sizeof(buf), "{\"ok\":true,\"vol\":%d}",
                         speakerGetVolume());
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

static esp_err_t handleCapture(httpd_req_t *req) {
  if (!cameraCamReady()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "camera not ready", HTTPD_RESP_USE_STRLEN);
  }
  StreamJpeg jpg = {};
  if (!takeStreamJpeg(&jpg)) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "capture failed", HTTPD_RESP_USE_STRLEN);
  }
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition",
                     "inline; filename=capture.jpg");
  const esp_err_t res =
      httpd_resp_send(req, reinterpret_cast<const char *>(jpg.buf), jpg.len);
  releaseStreamJpeg(&jpg);
  return res;
}

static const httpd_uri_t kUriLive = {.uri = "/api/live",
                                     .method = HTTP_GET,
                                     .handler = handleLive,
                                     .user_ctx = nullptr};
static const httpd_uri_t kUriRadar = {.uri = "/api/radar",
                                      .method = HTTP_GET,
                                      .handler = handleRadar,
                                      .user_ctx = nullptr};
static const httpd_uri_t kUriRadarSse = {.uri = "/api/radar/sse",
                                         .method = HTTP_GET,
                                         .handler = handleRadarSse,
                                         .user_ctx = nullptr};
static const httpd_uri_t kUriRadarCfgGet = {.uri = "/api/radar/config",
                                            .method = HTTP_GET,
                                            .handler = handleRadarConfigGet,
                                            .user_ctx = nullptr};
static const httpd_uri_t kUriRadarCfgPost = {.uri = "/api/radar/config",
                                             .method = HTTP_POST,
                                             .handler = handleRadarConfigPost,
                                             .user_ctx = nullptr};
static const httpd_uri_t kUriRadarNoise = {.uri = "/api/radar/noise",
                                           .method = HTTP_POST,
                                           .handler = handleRadarNoise,
                                           .user_ctx = nullptr};
static const httpd_uri_t kUriRadarDeviceGet = {.uri = "/api/radar/device",
                                               .method = HTTP_GET,
                                               .handler = handleRadarDeviceGet,
                                               .user_ctx = nullptr};
static const httpd_uri_t kUriRadarDevicePost = {
    .uri = "/api/radar/device",
    .method = HTTP_POST,
    .handler = handleRadarDevicePost,
    .user_ctx = nullptr};
static const httpd_uri_t kUriWifiLogs = {.uri = "/api/wifi/logs",
                                         .method = HTTP_GET,
                                         .handler = handleWifiLogs,
                                         .user_ctx = nullptr};
static const httpd_uri_t kUriWeb = {.uri = "/web",
                                    .method = HTTP_GET,
                                    .handler = handleWeb,
                                    .user_ctx = nullptr};
static const httpd_uri_t kUriWebIndex = {.uri = "/web/index.html",
                                         .method = HTTP_GET,
                                         .handler = handleWeb,
                                         .user_ctx = nullptr};
static const httpd_uri_t kUriWebLd2410c = {.uri = "/web/ld2410c.html",
                                           .method = HTTP_GET,
                                           .handler = handleWebLd2410c,
                                           .user_ctx = nullptr};
static const httpd_uri_t kUriWebLd1125h = {.uri = "/web/ld1125h.html",
                                           .method = HTTP_GET,
                                           .handler = handleWebLd1125h,
                                           .user_ctx = nullptr};
static const httpd_uri_t kUriRoot = {.uri = "/",
                                     .method = HTTP_GET,
                                     .handler = handleRoot,
                                     .user_ctx = nullptr};
static const httpd_uri_t kUriDetect = {.uri = "/api/detect",
                                       .method = HTTP_POST,
                                       .handler = handleDetect,
                                       .user_ctx = nullptr};
static const httpd_uri_t kUriCapture = {.uri = "/capture",
                                        .method = HTTP_GET,
                                        .handler = handleCapture,
                                        .user_ctx = nullptr};
static const httpd_uri_t kUriPlay = {.uri = "/api/play",
                                     .method = HTTP_POST,
                                     .handler = handlePlay,
                                     .user_ctx = nullptr};
static const httpd_uri_t kUriVolume = {.uri = "/api/volume",
                                       .method = HTTP_POST,
                                       .handler = handleVolume,
                                       .user_ctx = nullptr};
static const httpd_uri_t kUriVolumeGet = {.uri = "/api/volume",
                                          .method = HTTP_GET,
                                          .handler = handleVolume,
                                          .user_ctx = nullptr};

static TaskHandle_t s_liveListen = nullptr;

static void serveLiveClient(int fd) {
  (void)setNonBlock(fd);
  char req[128];
  if (waitFd(fd, false, 1000)) {
    (void)::recv(fd, req, sizeof(req), 0);
  }
  static const char kHdr[] =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/event-stream\r\n"
      "Cache-Control: no-cache\r\n"
      "Connection: keep-alive\r\n"
      "Access-Control-Allow-Origin: *\r\n"
      "\r\n";
  if (sendAll(fd, kHdr, sizeof(kHdr) - 1, 3000) != SendResult::Ok) {
    ::close(fd);
    return;
  }

  const int rssiOpen =
      (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : 0;
  wifiLog("SSE open rssi=%d heap=%u", rssiOpen, (unsigned)ESP.getFreeHeap());

  char live[800];
  char frame[860];
  int frames = 0;
  const uint32_t t0 = millis();
  uint32_t lastBeatMs = t0;
  const char *why = "client_gone";
  while (true) {
    const int n = formatLiveWithRssi(live, sizeof(live));
    if (n < 0) {
      why = "format_fail";
      break;
    }
    const int flen = snprintf(frame, sizeof(frame), "data: %.*s\n\n", n, live);
    if (flen < 0) {
      why = "format_fail";
      break;
    }
    const SendResult sent = sendAll(fd, frame, static_cast<size_t>(flen), 8000);
    if (sent != SendResult::Ok) {
      why = sent == SendResult::PeerDead ? "client_gone" : "send_timeout";
      break;
    }
    ++frames;
    const uint32_t nowMs = millis();
    if ((nowMs - lastBeatMs) >= 60000) {
      lastBeatMs = nowMs;
      const int rssi =
          (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : (int)s_lastRssi;
      wifiLog("SSE still open frames=%d rssi=%d heap=%u", frames, rssi,
              (unsigned)ESP.getFreeHeap());
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  const int rssiEnd =
      (WiFi.status() == WL_CONNECTED) ? (int)WiFi.RSSI() : (int)s_lastRssi;
  wifiLog("SSE end why=%s frames=%d ms=%lu rssi=%d heap=%u", why, frames,
          (unsigned long)(millis() - t0), rssiEnd, (unsigned)ESP.getFreeHeap());
  ::close(fd);
}

static void liveListenTask(void * /*arg*/) {
  while (true) {
    const int listenFd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listenFd < 0) {
      wifiLog("live: socket failed errno=%d", errno);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    int yes = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(kLivePort);
    if (::bind(listenFd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) <
            0 ||
        ::listen(listenFd, 1) < 0) {
      wifiLog("live: bind :%u failed errno=%d", (unsigned)kLivePort, errno);
      ::close(listenFd);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    (void)setNonBlock(listenFd);
    wifiLog("live listening :%u", (unsigned)kLivePort);
    while (true) {
      if (!waitFd(listenFd, false, 1000)) {
        continue;
      }
      const int clientFd = ::accept(listenFd, nullptr, nullptr);
      if (clientFd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          continue;
        }
        wifiLog("live: accept failed errno=%d", errno);
        break;
      }
      serveLiveClient(clientFd);
    }
    ::close(listenFd);
    vTaskDelay(pdMS_TO_TICKS(200));
  }
}

static void startLiveListen(void) {
  if (s_liveListen != nullptr) {
    return;
  }
  const BaseType_t ok = xTaskCreatePinnedToCore(
      liveListenTask, "live_sse", 8192, nullptr, 5, &s_liveListen, 0);
  if (ok != pdPASS) {
    s_liveListen = nullptr;
    wifiLog("live: task failed");
  }
}

static void startHttpServers(void) {
  if (s_httpStarted) {
    return;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 20;
  // Headroom for stream listen + one client + radar SSE.
  config.max_open_sockets = 7;
  config.lru_purge_enable = false;
  config.send_wait_timeout = 15;
  config.stack_size = 12288;

  if (httpd_start(&s_httpd, &config) != ESP_OK) {
    Serial.println("httpd :80 start failed");
    return;
  }
  httpd_register_uri_handler(s_httpd, &kUriRoot);
  httpd_register_uri_handler(s_httpd, &kUriWeb);
  httpd_register_uri_handler(s_httpd, &kUriWebIndex);
  httpd_register_uri_handler(s_httpd, &kUriWebLd2410c);
  httpd_register_uri_handler(s_httpd, &kUriWebLd1125h);
  httpd_register_uri_handler(s_httpd, &kUriLive);
  httpd_register_uri_handler(s_httpd, &kUriRadar);
  httpd_register_uri_handler(s_httpd, &kUriRadarSse);
  httpd_register_uri_handler(s_httpd, &kUriRadarCfgGet);
  httpd_register_uri_handler(s_httpd, &kUriRadarCfgPost);
  httpd_register_uri_handler(s_httpd, &kUriRadarNoise);
  httpd_register_uri_handler(s_httpd, &kUriRadarDeviceGet);
  httpd_register_uri_handler(s_httpd, &kUriRadarDevicePost);
  httpd_register_uri_handler(s_httpd, &kUriWifiLogs);
  httpd_register_uri_handler(s_httpd, &kUriDetect);
  httpd_register_uri_handler(s_httpd, &kUriCapture);
  httpd_register_uri_handler(s_httpd, &kUriPlay);
  httpd_register_uri_handler(s_httpd, &kUriVolume);
  httpd_register_uri_handler(s_httpd, &kUriVolumeGet);

  if (!ensureJpegCopy()) {
    Serial.println("stream: jpeg buffer missing");
  }
  startStreamPump();
  startStreamListen();
  startLiveListen();

  s_httpStarted = true;
}

static void startMdns(void) {
  if (s_mdnsStarted) {
    return;
  }
  if (!MDNS.begin(kMdnsHost)) {
    wifiLog("mDNS start failed");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  s_mdnsStarted = true;
  wifiLog("mDNS: http://%s.local/", kMdnsHost);
}

static const char *wifiStatusName(wl_status_t st) {
  switch (st) {
  case WL_IDLE_STATUS:
    return "IDLE";
  case WL_NO_SSID_AVAIL:
    return "NO_SSID";
  case WL_SCAN_COMPLETED:
    return "SCAN_DONE";
  case WL_CONNECTED:
    return "CONNECTED";
  case WL_CONNECT_FAILED:
    return "CONNECT_FAIL";
  case WL_CONNECTION_LOST:
    return "CONN_LOST";
  case WL_DISCONNECTED:
    return "DISCONNECTED";
  default:
    return "OTHER";
  }
}

static const char *wifiDisconnectReasonName(uint8_t reason) {
  // Names for common esp_wifi reasons (IDF enum names differ by version).
  switch (reason) {
  case 1:
    return "UNSPECIFIED";
  case 2:
    return "AUTH_EXPIRE";
  case 3:
    return "AUTH_LEAVE";
  case 4:
    return "ASSOC_EXPIRE";
  case 5:
    return "ASSOC_TOOMANY";
  case 6:
    return "NOT_AUTHED";
  case 7:
    return "NOT_ASSOCED";
  case 8:
    return "ASSOC_LEAVE";
  case 9:
    return "ASSOC_NOT_AUTHED";
  case 15:
    return "4WAY_HANDSHAKE_TIMEOUT";
  case 16:
    return "GROUP_KEY_UPDATE_TIMEOUT";
  case 200:
    return "BEACON_TIMEOUT";
  case 201:
    return "NO_AP_FOUND";
  case 202:
    return "AUTH_FAIL";
  case 203:
    return "ASSOC_FAIL";
  case 204:
    return "HANDSHAKE_TIMEOUT";
  case 205:
    return "CONNECTION_FAIL";
  default:
    return "UNKNOWN";
  }
}

static const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
  case ESP_RST_POWERON:
    return "POWERON";
  case ESP_RST_EXT:
    return "EXT";
  case ESP_RST_SW:
    return "SW";
  case ESP_RST_PANIC:
    return "PANIC";
  case ESP_RST_INT_WDT:
    return "INT_WDT";
  case ESP_RST_TASK_WDT:
    return "TASK_WDT";
  case ESP_RST_WDT:
    return "WDT";
  case ESP_RST_DEEPSLEEP:
    return "DEEPSLEEP";
  case ESP_RST_BROWNOUT:
    return "BROWNOUT";
  case ESP_RST_SDIO:
    return "SDIO";
  default:
    return "OTHER";
  }
}

static void logWifiConnected(const char *tag) {
  s_lastRssi = (int8_t)WiFi.RSSI();
  s_connectedSinceMs = millis();
  s_lastRssiLogMs = s_connectedSinceMs;
  s_hbRssi = s_lastRssi;
  s_haveHbRssi = true;
  wifiLog(
      "WiFi %s ssid=\"%s\" ip=%s gw=%s rssi=%d ch=%u bssid=%s heap=%u min_heap=%u",
      tag, s_ssid, WiFi.localIP().toString().c_str(),
      WiFi.gatewayIP().toString().c_str(), (int)s_lastRssi,
      (unsigned)WiFi.channel(), WiFi.BSSIDstr().c_str(),
      (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
}

static void onWifiArduinoEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
  case ARDUINO_EVENT_WIFI_STA_CONNECTED:
    wifiLog("WiFi event STA_CONNECTED ch=%u",
            (unsigned)info.wifi_sta_connected.channel);
    break;
  case ARDUINO_EVENT_WIFI_STA_GOT_IP:
    wifiLog("WiFi event GOT_IP %s",
            IPAddress(info.got_ip.ip_info.ip.addr).toString().c_str());
    break;
  case ARDUINO_EVENT_WIFI_STA_LOST_IP:
    wifiLog("WiFi event LOST_IP");
    break;
  case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
    const uint8_t reason = info.wifi_sta_disconnected.reason;
    s_lastDisconnectReason = reason;
    s_haveDisconnectReason = true;
    wifiLog(
        "WiFi event DISCONNECTED reason=%u (%s) rssi_before=%d uptime_ms=%lu heap=%u min_heap=%u",
        (unsigned)reason, wifiDisconnectReasonName(reason), (int)s_lastRssi,
        (unsigned long)(s_connectedSinceMs ? (millis() - s_connectedSinceMs)
                                           : 0),
        (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
    break;
  }
  default:
    break;
  }
}

static void hookWifiEvents(void) {
  if (s_wifiEventsHooked) {
    return;
  }
  WiFi.onEvent(onWifiArduinoEvent);
  s_wifiEventsHooked = true;
}

static bool applyStaConfig(void) {
  wifi_config_t conf;
  memset(&conf, 0, sizeof(conf));
  memcpy(conf.sta.ssid, s_ssid, strnlen(s_ssid, sizeof(conf.sta.ssid)));
  memcpy(conf.sta.password, s_pass, strnlen(s_pass, sizeof(conf.sta.password)));
  // Fast scan often returns NO_AP_FOUND on the first try after the link drops.
  conf.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  conf.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
  conf.sta.threshold.rssi = -127;
  conf.sta.threshold.authmode =
      s_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
  conf.sta.pmf_cfg.capable = true;
  conf.sta.pmf_cfg.required = false;
  conf.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
  conf.sta.failure_retry_cnt = 3;
  const esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &conf);
  if (err != ESP_OK) {
    wifiLog("WiFi set_config failed 0x%x (%s)", (unsigned)err,
            esp_err_to_name(err));
    return false;
  }
  return true;
}

static bool ensureStaStarted(void) {
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  if (!s_staReady || (WiFi.getMode() & WIFI_MODE_STA) == 0) {
    if (!WiFi.mode(WIFI_STA) || !WiFi.STA.begin(false)) {
      wifiLog("WiFi STA start failed");
      s_staReady = false;
      return false;
    }
    WiFi.setSleep(false);
    if (!applyStaConfig()) {
      s_staReady = false;
      return false;
    }
    if (!WiFi.STA.setInactiveTime(15)) {
      wifiLog("WiFi setInactiveTime(15) failed");
    }
    s_staReady = true;
  }
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  return true;
}

// Fallback only: one association attempt. Does not disconnect a live STA.
static void kickSta(const char *why) {
  const uint32_t now = millis();
  s_attemptMs = now == 0 ? 1 : now;
  s_lastWifiAttemptMs = s_attemptMs;
  s_haveHbRssi = false;
  hookWifiEvents();
  if (!ensureStaStarted()) {
    wifiLog("WiFi kick skipped why=%s (STA not started)", why);
    return;
  }
  const esp_err_t err = esp_wifi_connect();
  wifiLog(
      "WiFi connect why=%s ssid=\"%s\" status=%s(%d) err=%s reason=%u (%s)",
      why, s_ssid, wifiStatusName(WiFi.status()), (int)WiFi.status(),
      esp_err_to_name(err),
      s_haveDisconnectReason ? (unsigned)s_lastDisconnectReason : 0u,
      s_haveDisconnectReason
          ? wifiDisconnectReasonName(s_lastDisconnectReason)
          : "n/a");
  if (err == ESP_OK || err == ESP_ERR_WIFI_CONN) {
    return;
  }
  s_staReady = false;
}

static void ensureWifi(void) {
  if (s_ssid[0] == '\0') {
    return;
  }

  const uint32_t now = millis();
  const wl_status_t st = WiFi.status();
  const bool haveIp = st == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0;
  if (haveIp) {
    s_attemptMs = 0;
    s_lastRssi = (int8_t)WiFi.RSSI();
    if (s_lastWifiStatus != WL_CONNECTED) {
      logWifiConnected("OK");
      // Rebuild mDNS after every association. A stale responder leaves
      // petmonitor.local unanswered while the STA still holds an IP.
      stopMdns();
      startMdns();
      startHttpServers();
      wifiLog("HTTP  http://%s/web  live :%u  stream :81/stream",
              WiFi.localIP().toString().c_str(), (unsigned)kLivePort);
    } else if ((now - s_lastRssiLogMs) >= kWifiRssiLogMs) {
      s_lastRssiLogMs = now;
      if (s_haveHbRssi && ((int)s_hbRssi - (int)s_lastRssi) >= 10) {
        wifiLog("WiFi RSSI drop %d -> %d ch=%u bssid=%s", (int)s_hbRssi,
                (int)s_lastRssi, (unsigned)WiFi.channel(),
                WiFi.BSSIDstr().c_str());
      }
      s_hbRssi = s_lastRssi;
      s_haveHbRssi = true;
      wifiLog("WiFi heartbeat rssi=%d ch=%u heap=%u min_heap=%u up_s=%lu",
              (int)s_lastRssi, (unsigned)WiFi.channel(),
              (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap(),
              (unsigned long)((now - s_connectedSinceMs) / 1000UL));
    }
    s_lastWifiStatus = WL_CONNECTED;
    return;
  }

  if (s_lastWifiStatus == WL_CONNECTED) {
    wifiLog(
        "WiFi lost — status=%s(%d) last_rssi=%d reason=%u (%s) heap=%u min_heap=%u",
        wifiStatusName(st), (int)st, (int)s_lastRssi,
        s_haveDisconnectReason ? (unsigned)s_lastDisconnectReason : 0u,
        s_haveDisconnectReason
            ? wifiDisconnectReasonName(s_lastDisconnectReason)
            : "n/a",
        (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getMinFreeHeap());
  } else if (st != s_lastWifiStatus) {
    wifiLog("WiFi status %s(%d) -> %s(%d)", wifiStatusName(s_lastWifiStatus),
            (int)s_lastWifiStatus, wifiStatusName(st), (int)st);
  }
  s_lastWifiStatus = st;

  // STA_CONNECTED sets IDLE until DHCP finishes. Another esp_wifi_connect()
  // here restarts the join and the page stays unreachable.
  const bool waitingForIp = st == WL_IDLE_STATUS || st == WL_SCAN_COMPLETED;
  const uint32_t gap = waitingForIp ? 8000 : (s_connectedSinceMs == 0 ? 3000 : kWifiRetryMs);
  if (s_attemptMs != 0 && (now - s_attemptMs) < gap) {
    return;
  }
  kickSta(s_connectedSinceMs == 0 ? "boot" : "down");
}

static void trimInPlace(char *s) {
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n' ||
                   s[n - 1] == '\t')) {
    s[--n] = '\0';
  }
}

void wifiHttpSetSsid(const char *ssid) {
  if (ssid == nullptr) {
    ssid = "";
  }
  char s[kWifiStrMax] = {0};
  strncpy(s, ssid, kWifiStrMax - 1);
  trimInPlace(s);
  if (s[0] == '\0') {
    wifiLog("WiFi: empty ssid");
    return;
  }
  // Keep existing password when only SSID changes.
  if (!saveWifiCredsToNvs(s, s_pass)) {
    wifiLog("WiFi: NVS save failed");
    return;
  }
  wifiLog("WiFi ssid \"%s\" saved — connecting", s_ssid);
  s_staReady = false;
  s_attemptMs = 0;
  kickSta("ssid");
}

void wifiHttpSetPass(const char *pass) {
  if (pass == nullptr) {
    pass = "";
  }
  if (s_ssid[0] == '\0') {
    wifiLog("WiFi: set wifi_ssid= first");
    return;
  }
  char p[kWifiStrMax] = {0};
  strncpy(p, pass, kWifiStrMax - 1);
  trimInPlace(p);
  if (!saveWifiCredsToNvs(s_ssid, p)) {
    wifiLog("WiFi: NVS save failed");
    return;
  }
  wifiLog("WiFi pass saved for \"%s\" — connecting", s_ssid);
  s_staReady = false;
  s_attemptMs = 0;
  kickSta("pass");
}

void wifiHttpClearWifi(void) {
  wifiLog("WiFi credentials cleared");
  clearWifiCredsNvs();
  stopMdns();
  s_staReady = false;
  s_attemptMs = 0;
  WiFi.disconnect(true, false, 0);
  WiFi.mode(WIFI_OFF);
  s_lastWifiStatus = WL_DISCONNECTED;
}

void wifiHttpBegin(void) {
  if (s_started) {
    return;
  }
  const esp_reset_reason_t rr = esp_reset_reason();
  wifiLog("WiFi boot reset_reason=%d (%s) heap=%u", (int)rr,
          resetReasonName(rr), (unsigned)ESP.getFreeHeap());
  WiFi.persistent(false);
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  hookWifiEvents();
  loadWifiCredsFromNvs();
  s_started = true;
  if (s_ssid[0] == '\0') {
    wifiLog("No saved Wi-Fi — use wifi_ssid= / wifi_pass= over USB");
    return;
  }
  // Join the AP before camera/model init. The browser cannot open the page
  // until this board has an IP; nothing in the page turns the radio on.
  kickSta("boot");
  const uint32_t deadline = millis() + 12000;
  while ((int32_t)(deadline - millis()) > 0) {
    ensureWifi();
    if (WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0) {
      return;
    }
    delay(100);
  }
  wifiLog("WiFi still down after boot wait — retrying in background");
}

void wifiHttpLoop(void) {
  if (!s_started) {
    return;
  }
  ensureWifi();
}
