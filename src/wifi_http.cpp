#include "wifi_http.h"

#include "camera_cam.h"
#include "dog_detect.h"
#include "radar_sensor.h"
#include "speaker.h"

#include <Arduino.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <arpa/inet.h>
#include <errno.h>
#include <esp_camera.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_timer.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <img_converters.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static const char *kMdnsHost = "petmonitor";
static const char *kNvsNs = "wifi";
static const uint32_t kWifiRetryMs = 5000;
static constexpr size_t kWifiStrMax = 64;
static constexpr uint16_t kStreamPort = 81;

static Preferences s_prefs;
static httpd_handle_t s_httpd = nullptr;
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
  const uint32_t age = (live.last_ms == 0) ? 0 : (millis() - live.last_ms);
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

static void startHttpServers(void) {
  if (s_httpStarted) {
    return;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.ctrl_port = 32768;
  config.max_uri_handlers = 8;
  // Headroom for stream listen + one client + radar push TCP.
  config.max_open_sockets = 4;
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

  if (!ensureJpegCopy()) {
    Serial.println("stream: jpeg buffer missing");
  }
  startStreamPump();
  startStreamListen();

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
  WiFi.setSleep(false);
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
  WiFi.setSleep(false);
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
