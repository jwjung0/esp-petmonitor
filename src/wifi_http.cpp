#include "wifi_http.h"

#include "camera_cam.h"
#include "dog_detect.h"
#include "radar_sensor.h"
#include "speaker.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_camera.h>
#include <esp_http_server.h>
#include <esp_timer.h>
#include <img_converters.h>
#include <stdlib.h>
#include <string.h>

static const char *kMdnsHost = "petmonitor";
static const char *kNvsNs = "wifi";
static const uint32_t kWifiRetryMs = 5000;
static constexpr size_t kWifiStrMax = 64;

static Preferences s_prefs;
static httpd_handle_t s_httpd = nullptr;
static httpd_handle_t s_streamHttpd = nullptr;
static bool s_started = false;
static bool s_mdnsStarted = false;
static bool s_httpStarted = false;
static char s_ssid[kWifiStrMax] = {0};
static char s_pass[kWifiStrMax] = {0};
static uint32_t s_lastWifiAttemptMs = 0;
static wl_status_t s_lastWifiStatus = WL_IDLE_STATUS;

#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE =
    "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART =
    "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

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

static void loadWifiCredsFromNvs(void) {
  s_ssid[0] = '\0';
  s_pass[0] = '\0';
  if (!s_prefs.begin(kNvsNs, true)) {
    return;
  }
  const String ssid = s_prefs.getString("ssid", "");
  const String pass = s_prefs.getString("pass", "");
  s_prefs.end();
  if (ssid.length() == 0 || ssid.length() >= kWifiStrMax) {
    return;
  }
  strncpy(s_ssid, ssid.c_str(), kWifiStrMax - 1);
  s_ssid[kWifiStrMax - 1] = '\0';
  if (pass.length() < kWifiStrMax) {
    strncpy(s_pass, pass.c_str(), kWifiStrMax - 1);
    s_pass[kWifiStrMax - 1] = '\0';
  }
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

static esp_err_t handleLive(httpd_req_t *req) {
  RadarLive live;
  radarSensorGetLive(&live);
  const uint32_t age =
      (live.last_ms == 0) ? 0 : (millis() - live.last_ms);
  char buf[48];
  const int n = snprintf(buf, sizeof(buf), "%s,%.2f,%lu", modeStr(live.mode),
                         live.distance_raw_m, (unsigned long)age);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

static esp_err_t handleDetect(httpd_req_t *req) {
  char onBuf[8] = {0};
  if (!queryGet(req, "on", onBuf, sizeof(onBuf))) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"missing on\"}",
                           HTTPD_RESP_USE_STRLEN);
  }
  const bool enabled =
      (strcmp(onBuf, "1") == 0 || strcmp(onBuf, "true") == 0 ||
       strcmp(onBuf, "TRUE") == 0 || strcmp(onBuf, "on") == 0 ||
       strcmp(onBuf, "ON") == 0);
  dogDetectSetEnabled(enabled);
  char buf[64];
  const int n =
      snprintf(buf, sizeof(buf), "{\"ok\":true,\"detect_on\":%s}",
               dogDetectEnabled() ? "true" : "false");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

struct StreamJpeg {
  uint8_t *buf;
  size_t len;
  bool heap;
  camera_fb_t *heldFb;
};

static bool takeStreamJpeg(StreamJpeg *out) {
  out->buf = nullptr;
  out->len = 0;
  out->heap = false;
  out->heldFb = nullptr;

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
    out->heap = true;
    return true;
  }

  out->buf = fb->buf;
  out->len = fb->len;
  out->heldFb = fb;
  cameraCamUnlock();
  return true;
}

static void releaseStreamJpeg(StreamJpeg *j) {
  if (j == nullptr) {
    return;
  }
  if (j->heap && j->buf != nullptr) {
    free(j->buf);
  }
  if (j->heldFb != nullptr) {
    cameraCamLock();
    cameraCamFbReturn(j->heldFb);
    cameraCamUnlock();
  }
  j->buf = nullptr;
  j->len = 0;
  j->heap = false;
  j->heldFb = nullptr;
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
  const int n =
      snprintf(buf, sizeof(buf), "{\"ok\":true,\"vol\":%d}", speakerGetVolume());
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
  const int n =
      snprintf(buf, sizeof(buf), "{\"ok\":true,\"vol\":%d}", speakerGetVolume());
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
  const esp_err_t res = httpd_resp_send(
      req, reinterpret_cast<const char *>(jpg.buf), jpg.len);
  releaseStreamJpeg(&jpg);
  return res;
}

static esp_err_t handleStream(httpd_req_t *req) {
  if (!cameraCamReady()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "camera not ready", HTTPD_RESP_USE_STRLEN);
  }

  esp_err_t res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) {
    return res;
  }
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  static const int64_t kMinFrameDetectUs = 100000;
  static const int64_t kMinFrameJpegUs = 125000;
  httpd_resp_set_hdr(req, "X-Framerate", cameraCamDetectMode() ? "10" : "8");
  char partBuf[64];
  int64_t lastFrameUs = 0;
  int consecutiveFail = 0;
  while (true) {
    const int64_t minUs =
        cameraCamDetectMode() ? kMinFrameDetectUs : kMinFrameJpegUs;
    const int64_t nowUs = esp_timer_get_time();
    const int64_t waitUs = minUs - (nowUs - lastFrameUs);
    if (lastFrameUs != 0 && waitUs > 2000) {
      delay(static_cast<uint32_t>((waitUs + 500) / 1000));
    }

    StreamJpeg jpg = {};
    if (!takeStreamJpeg(&jpg)) {
      consecutiveFail++;
      if (consecutiveFail >= 50) {
        Serial.println("stream: fb null (give up)");
        res = ESP_FAIL;
        break;
      }
      if ((consecutiveFail % 10) == 1) {
        Serial.printf("stream: fb null, retry %d\n", consecutiveFail);
      }
      delay(150);
      continue;
    }
    consecutiveFail = 0;

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) {
      const size_t hlen =
          snprintf(partBuf, sizeof(partBuf), STREAM_PART, (unsigned)jpg.len);
      res = httpd_resp_send_chunk(req, partBuf, hlen);
    }
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(jpg.buf),
                                  jpg.len);
    }
    releaseStreamJpeg(&jpg);
    lastFrameUs = esp_timer_get_time();
    if (res != ESP_OK) {
      break;
    }
  }
  return res;
}

static const httpd_uri_t kUriLive = {.uri = "/api/live",
                                     .method = HTTP_GET,
                                     .handler = handleLive,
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
static const httpd_uri_t kUriStream = {.uri = "/stream",
                                       .method = HTTP_GET,
                                       .handler = handleStream,
                                       .user_ctx = nullptr};

static void startHttpServers(void) {
  if (s_httpStarted) {
    return;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 8;
  config.max_open_sockets = 7;
  config.lru_purge_enable = true;
  config.stack_size = 8192;

  if (httpd_start(&s_httpd, &config) != ESP_OK) {
    Serial.println("httpd :80 start failed");
    return;
  }
  httpd_register_uri_handler(s_httpd, &kUriLive);
  httpd_register_uri_handler(s_httpd, &kUriDetect);
  httpd_register_uri_handler(s_httpd, &kUriCapture);
  httpd_register_uri_handler(s_httpd, &kUriPlay);
  httpd_register_uri_handler(s_httpd, &kUriVolume);
  httpd_register_uri_handler(s_httpd, &kUriVolumeGet);

  config.server_port = 81;
  config.ctrl_port = 32769;
  config.max_uri_handlers = 2;
  if (httpd_start(&s_streamHttpd, &config) != ESP_OK) {
    Serial.println("httpd :81 stream start failed");
  } else {
    httpd_register_uri_handler(s_streamHttpd, &kUriStream);
  }

  s_httpStarted = true;
}

static void startMdns(void) {
  if (s_mdnsStarted) {
    return;
  }
  if (!MDNS.begin(kMdnsHost)) {
    Serial.println("mDNS start failed");
    return;
  }
  MDNS.addService("http", "tcp", 80);
  s_mdnsStarted = true;
  Serial.printf("mDNS: http://%s.local/\n", kMdnsHost);
}

static void beginStaConnect(void) {
  if (s_ssid[0] == '\0') {
    Serial.println("WiFi: no credentials — set wifi_ssid= / wifi_pass=");
    return;
  }
  stopMdns();
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  s_lastWifiAttemptMs = 0;
  s_lastWifiStatus = WL_IDLE_STATUS;
  Serial.printf("WiFi connecting to \"%s\"...\n", s_ssid);
  WiFi.begin(s_ssid, s_pass);
}

static void ensureWifi(void) {
  if (s_ssid[0] == '\0') {
    return;
  }

  const wl_status_t st = WiFi.status();
  if (st == WL_CONNECTED) {
    if (s_lastWifiStatus != WL_CONNECTED) {
      Serial.printf("WiFi OK  %s  IP %s\n", s_ssid,
                    WiFi.localIP().toString().c_str());
      startMdns();
      startHttpServers();
      Serial.printf("HTTP  http://%s/api/live  stream :81/stream\n",
                    WiFi.localIP().toString().c_str());
    }
    s_lastWifiStatus = WL_CONNECTED;
    return;
  }

  if (s_lastWifiStatus == WL_CONNECTED) {
    Serial.println("WiFi lost — reconnecting");
  }
  s_lastWifiStatus = st;

  const uint32_t now = millis();
  if (s_lastWifiAttemptMs != 0 && (now - s_lastWifiAttemptMs) < kWifiRetryMs) {
    return;
  }
  s_lastWifiAttemptMs = now;
  Serial.printf("WiFi connecting to \"%s\"...\n", s_ssid);
  WiFi.disconnect(false);
  WiFi.begin(s_ssid, s_pass);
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
    Serial.println("WiFi: empty ssid");
    return;
  }
  // Keep existing password when only SSID changes.
  if (!saveWifiCredsToNvs(s, s_pass)) {
    Serial.println("WiFi: NVS save failed");
    return;
  }
  Serial.printf("WiFi ssid \"%s\" saved — connecting\n", s_ssid);
  beginStaConnect();
}

void wifiHttpSetPass(const char *pass) {
  if (pass == nullptr) {
    pass = "";
  }
  if (s_ssid[0] == '\0') {
    Serial.println("WiFi: set wifi_ssid= first");
    return;
  }
  char p[kWifiStrMax] = {0};
  strncpy(p, pass, kWifiStrMax - 1);
  trimInPlace(p);
  if (!saveWifiCredsToNvs(s_ssid, p)) {
    Serial.println("WiFi: NVS save failed");
    return;
  }
  Serial.printf("WiFi pass saved for \"%s\" — connecting\n", s_ssid);
  beginStaConnect();
}

void wifiHttpClearWifi(void) {
  Serial.println("WiFi credentials cleared");
  clearWifiCredsNvs();
  stopMdns();
  WiFi.disconnect(true);
  s_lastWifiStatus = WL_DISCONNECTED;
}

void wifiHttpBegin(void) {
  if (s_started) {
    return;
  }
  WiFi.persistent(false);
  WiFi.setSleep(false);
  loadWifiCredsFromNvs();
  s_started = true;
  if (s_ssid[0] == '\0') {
    Serial.println("No saved Wi-Fi — use wifi_ssid= / wifi_pass= over USB");
  } else {
    beginStaConnect();
  }
}

void wifiHttpLoop(void) {
  if (!s_started) {
    return;
  }
  ensureWifi();
}
