#include "web_portal.h"

#include "camera_cam.h"
#include "radar_sensor.h"
#include "web_page.h"

#include <Arduino.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_camera.h>
#include <esp_http_server.h>
#include <esp_timer.h>
#include <stdlib.h>
#include <string.h>

static const char *kApSsid = "HomeCam";
static const char *kMdnsHost = "homecam";
static const IPAddress kApIp(192, 168, 4, 1);
static const IPAddress kApMask(255, 255, 255, 0);
static const uint16_t kDnsPort = 53;

static DNSServer s_dns;
static httpd_handle_t s_httpd = nullptr;
static httpd_handle_t s_streamHttpd = nullptr;
static bool s_started = false;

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

static esp_err_t sendRedirectRoot(httpd_req_t *req) {
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, "", 0);
}

static esp_err_t handleRoot(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  return httpd_resp_send(req, WEB_PAGE_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handleLive(httpd_req_t *req) {
  RadarLive live;
  RadarConfig cfg;
  radarSensorGetLive(&live);
  radarSensorGetConfig(&cfg);

  const uint32_t age =
      (live.last_ms == 0) ? 0 : (millis() - live.last_ms);

  char buf[480];
  const int n = snprintf(
      buf, sizeof(buf),
      "{\"mode\":\"%s\",\"dis\":%.2f,\"dis_raw\":%.2f,\"age_ms\":%lu,"
      "\"rmax\":%.2f,\"mth1\":%.0f,\"mth2\":%.0f,\"mth3\":%.0f,"
      "\"clear_s\":%.1f,\"mov_s\":%.1f,"
      "\"filter_on\":%s,\"filt_q\":%.2f,\"filt_r\":%.1f,"
      "\"cfg_ok\":%s,\"cfg_seq\":%lu,\"cam\":%s}",
      modeStr(live.mode), live.distance_m, live.distance_raw_m,
      (unsigned long)age, cfg.rmax, cfg.mth1, cfg.mth2, cfg.mth3, cfg.clear_s,
      cfg.mov_s, cfg.filter_enabled ? "true" : "false", cfg.filt_q, cfg.filt_r,
      cfg.valid ? "true" : "false", (unsigned long)cfg.seq,
      cameraCamReady() ? "true" : "false");

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  // Avoid keep-alive holding SoftAP socket slots under 250 ms polling.
  httpd_resp_set_hdr(req, "Connection", "close");
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

static bool queryGet(httpd_req_t *req, const char *key, char *out, size_t outLen) {
  if (outLen == 0) {
    return false;
  }
  out[0] = '\0';
  char query[160];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
    return false;
  }
  return httpd_query_key_value(query, key, out, outLen) == ESP_OK;
}

static esp_err_t handleFilter(httpd_req_t *req) {
  char onBuf[8] = {0};
  char qBuf[16] = {0};
  char rBuf[16] = {0};

  if (!queryGet(req, "filter_on", onBuf, sizeof(onBuf))) {
    httpd_resp_set_status(req, "400 Bad Request");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"ok\":false,\"err\":\"missing filter_on\"}",
                           HTTPD_RESP_USE_STRLEN);
  }

  RadarConfig cfg;
  radarSensorGetConfig(&cfg);

  const bool enabled =
      (strcmp(onBuf, "1") == 0 || strcmp(onBuf, "true") == 0 ||
       strcmp(onBuf, "TRUE") == 0 || strcmp(onBuf, "on") == 0 ||
       strcmp(onBuf, "ON") == 0);
  float q = cfg.filt_q;
  float r = cfg.filt_r;
  if (queryGet(req, "filt_q", qBuf, sizeof(qBuf)) && qBuf[0] != '\0') {
    q = strtof(qBuf, nullptr);
  }
  if (queryGet(req, "filt_r", rBuf, sizeof(rBuf)) && rBuf[0] != '\0') {
    r = strtof(rBuf, nullptr);
  }

  radarSensorApplyFilterConfig(enabled, q, r);
  radarSensorGetConfig(&cfg);

  char buf[160];
  const int n = snprintf(
      buf, sizeof(buf),
      "{\"ok\":true,\"filter_on\":%s,\"filt_q\":%.2f,\"filt_r\":%.1f,\"cfg_seq\":%lu}",
      cfg.filter_enabled ? "true" : "false", cfg.filt_q, cfg.filt_r,
      (unsigned long)cfg.seq);

  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  return httpd_resp_send(req, buf, n > 0 ? n : 0);
}

static esp_err_t handleCapture(httpd_req_t *req) {
  if (!cameraCamReady()) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "camera not ready", HTTPD_RESP_USE_STRLEN);
  }

  camera_fb_t *fb = esp_camera_fb_get();
  if (fb == nullptr) {
    httpd_resp_set_status(req, "500 Internal Server Error");
    return httpd_resp_send(req, "capture failed", HTTPD_RESP_USE_STRLEN);
  }

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition",
                     "inline; filename=capture.jpg");
  const esp_err_t res =
      httpd_resp_send(req, reinterpret_cast<const char *>(fb->buf), fb->len);
  esp_camera_fb_return(fb);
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
  httpd_resp_set_hdr(req, "X-Framerate", "10");

  // Cap SoftAP MJPEG — uncapped grab/send floods Wi‑Fi and looks like flicker.
  static const int64_t kMinFrameUs = 100000; // ~10 FPS
  char partBuf[64];
  int64_t lastFrameUs = 0;
  while (true) {
    const int64_t nowUs = esp_timer_get_time();
    const int64_t waitUs = kMinFrameUs - (nowUs - lastFrameUs);
    if (lastFrameUs != 0 && waitUs > 2000) {
      delay(static_cast<uint32_t>((waitUs + 500) / 1000));
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if (fb == nullptr) {
      Serial.println("stream: fb null");
      res = ESP_FAIL;
      break;
    }

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) {
      const size_t hlen =
          snprintf(partBuf, sizeof(partBuf), STREAM_PART, fb->len);
      res = httpd_resp_send_chunk(req, partBuf, hlen);
    }
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, reinterpret_cast<const char *>(fb->buf),
                                  fb->len);
    }
    esp_camera_fb_return(fb);
    lastFrameUs = esp_timer_get_time();
    if (res != ESP_OK) {
      break;
    }
  }
  return res;
}

static const httpd_uri_t kUriRoot = {
    .uri = "/", .method = HTTP_GET, .handler = handleRoot, .user_ctx = nullptr};
static const httpd_uri_t kUriLive = {.uri = "/api/live",
                                     .method = HTTP_GET,
                                     .handler = handleLive,
                                     .user_ctx = nullptr};
static const httpd_uri_t kUriFilter = {.uri = "/api/filter",
                                       .method = HTTP_POST,
                                       .handler = handleFilter,
                                       .user_ctx = nullptr};
static const httpd_uri_t kUriCapture = {.uri = "/capture",
                                        .method = HTTP_GET,
                                        .handler = handleCapture,
                                        .user_ctx = nullptr};
static const httpd_uri_t kUriStream = {.uri = "/stream",
                                       .method = HTTP_GET,
                                       .handler = handleStream,
                                       .user_ctx = nullptr};
static const httpd_uri_t kUri204 = {.uri = "/generate_204",
                                    .method = HTTP_GET,
                                    .handler = sendRedirectRoot,
                                    .user_ctx = nullptr};
static const httpd_uri_t kUriHotspot = {.uri = "/hotspot-detect.html",
                                        .method = HTTP_GET,
                                        .handler = sendRedirectRoot,
                                        .user_ctx = nullptr};
static const httpd_uri_t kUriConnect = {.uri = "/connecttest.txt",
                                        .method = HTTP_GET,
                                        .handler = sendRedirectRoot,
                                        .user_ctx = nullptr};
static const httpd_uri_t kUriNcsi = {.uri = "/ncsi.txt",
                                     .method = HTTP_GET,
                                     .handler = sendRedirectRoot,
                                     .user_ctx = nullptr};

static esp_err_t handleNotFound(httpd_req_t *req, httpd_err_code_t /*err*/) {
  // Captive clients probe many paths — keep responses tiny so they
  // do not starve /api/live on the SoftAP socket budget.
  return sendRedirectRoot(req);
}

void webPortalBegin(void) {
  if (s_started) {
    return;
  }

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  // SoftAP must stay awake: modem sleep drops DHCP/HTTP.
  WiFi.setSleep(false);
  WiFi.softAPConfig(kApIp, kApIp, kApMask);
  const bool apOk = WiFi.softAP(kApSsid, nullptr, 1, 0, 4);
  Serial.printf("SoftAP \"%s\" %s\n", kApSsid, apOk ? "OK" : "FAIL");

  s_dns.start(kDnsPort, "*", kApIp);

  if (!MDNS.begin(kMdnsHost)) {
    Serial.println("mDNS start failed");
  } else {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("mDNS: http://%s.local/\n", kMdnsHost);
  }

  // Portal + radar API on :80. MJPEG stream on :81 so the long-lived
  // /stream handler cannot starve /api/live (classic ESP32 SoftAP issue).
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 12;
  config.max_open_sockets = 7;
  config.lru_purge_enable = true;
  config.stack_size = 8192;

  if (httpd_start(&s_httpd, &config) != ESP_OK) {
    Serial.println("httpd :80 start failed");
    return;
  }

  httpd_register_uri_handler(s_httpd, &kUriRoot);
  httpd_register_uri_handler(s_httpd, &kUriLive);
  httpd_register_uri_handler(s_httpd, &kUriFilter);
  httpd_register_uri_handler(s_httpd, &kUriCapture);
  httpd_register_uri_handler(s_httpd, &kUri204);
  httpd_register_uri_handler(s_httpd, &kUriHotspot);
  httpd_register_uri_handler(s_httpd, &kUriConnect);
  httpd_register_uri_handler(s_httpd, &kUriNcsi);
  httpd_register_err_handler(s_httpd, HTTPD_404_NOT_FOUND, handleNotFound);

  config.server_port = 81;
  config.ctrl_port = 32769;
  config.max_uri_handlers = 2;
  if (httpd_start(&s_streamHttpd, &config) != ESP_OK) {
    Serial.println("httpd :81 stream start failed");
  } else {
    httpd_register_uri_handler(s_streamHttpd, &kUriStream);
  }

  s_started = true;
  Serial.printf("HTTP  http://%s/   stream :81/stream\n",
                kApIp.toString().c_str());
  Serial.println("  also http://homecam.local/  http://homecam.monitor/");
}

void webPortalLoop(void) {
  if (!s_started) {
    return;
  }
  s_dns.processNextRequest();
}
