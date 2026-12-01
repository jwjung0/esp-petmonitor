#include "dog_detect.h"

#include "camera_cam.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <string.h>

#include <list>

#include "dog_detect.hpp"
#include "dl_image_define.hpp"

static constexpr float kScoreThr = 0.6f;
static constexpr int kMaxBoxes = 4;
static constexpr size_t kQvgaRgb565Bytes = 320 * 240 * 2;
// Pace inference so stream can keep ~10 FPS.
// Unpaced detect spun the camera lock as fast as the model allowed.
static constexpr uint32_t kDetectIntervalMs = 300;
static constexpr UBaseType_t kDetectTaskPrio = 1;

// Detect on: RGB565 + inference + boxes. Off: native JPEG, inference idle.
static bool s_enabled = false;
static bool s_started = false;
static DogDetect *s_model = nullptr;
static SemaphoreHandle_t s_resMux = nullptr;
static DogDetectTarget s_best = {};
static DogDetectTarget s_boxes[kMaxBoxes] = {};
static int s_boxCount = 0;
static uint8_t *s_frameCopy = nullptr;
static TaskHandle_t s_task = nullptr;

bool dogDetectEnabled(void) { return s_enabled; }

void dogDetectGetBest(DogDetectTarget *out) {
  if (out == nullptr) {
    return;
  }
  if (s_resMux != nullptr) {
    xSemaphoreTake(s_resMux, portMAX_DELAY);
  }
  *out = s_best;
  if (s_resMux != nullptr) {
    xSemaphoreGive(s_resMux);
  }
}

static void publishResults(const std::list<dl::detect::result_t> &res) {
  DogDetectTarget best = {};
  DogDetectTarget boxes[kMaxBoxes] = {};
  int count = 0;

  for (const auto &r : res) {
    if (r.score < kScoreThr || r.box.size() < 4) {
      continue;
    }
    DogDetectTarget t = {};
    t.valid = true;
    t.score = r.score;
    t.x1 = r.box[0];
    t.y1 = r.box[1];
    t.x2 = r.box[2];
    t.y2 = r.box[3];
    t.cx = (t.x1 + t.x2) / 2;
    t.cy = (t.y1 + t.y2) / 2;

    if (count < kMaxBoxes) {
      boxes[count++] = t;
    }
    if (!best.valid || t.score > best.score) {
      best = t;
    }
  }

  xSemaphoreTake(s_resMux, portMAX_DELAY);
  s_best = best;
  s_boxCount = count;
  memcpy(s_boxes, boxes, sizeof(boxes));
  xSemaphoreGive(s_resMux);

  static uint32_t lastLogMs = 0;
  const uint32_t now = millis();
  if (now - lastLogMs >= 500) {
    lastLogMs = now;
    if (best.valid) {
      Serial.printf("dog: score=%.2f box=[%d,%d,%d,%d] cx=%d cy=%d n=%d\n",
                    best.score, best.x1, best.y1, best.x2, best.y2, best.cx,
                    best.cy, count);
    } else {
      Serial.println("dog: no target");
    }
  }
}

static void drawRectRgb565(uint16_t *pixels, int width, int height, int x1,
                           int y1, int x2, int y2, uint16_t color) {
  if (width <= 0 || height <= 0) {
    return;
  }
  if (x1 > x2) {
    const int t = x1;
    x1 = x2;
    x2 = t;
  }
  if (y1 > y2) {
    const int t = y1;
    y1 = y2;
    y2 = t;
  }
  if (x1 < 0) {
    x1 = 0;
  }
  if (y1 < 0) {
    y1 = 0;
  }
  if (x2 >= width) {
    x2 = width - 1;
  }
  if (y2 >= height) {
    y2 = height - 1;
  }
  if (x1 >= x2 || y1 >= y2) {
    return;
  }

  auto put = [&](int x, int y) {
    if (x >= 0 && x < width && y >= 0 && y < height) {
      pixels[y * width + x] = color;
    }
  };

  // 2-pixel thick hollow rectangle (green).
  for (int t = 0; t < 2; t++) {
    const int ya = y1 + t;
    const int yb = y2 - t;
    const int xa = x1 + t;
    const int xb = x2 - t;
    for (int x = xa; x <= xb; x++) {
      put(x, ya);
      put(x, yb);
    }
    for (int y = ya; y <= yb; y++) {
      put(xa, y);
      put(xb, y);
    }
  }
}

void dogDetectDraw(camera_fb_t *fb) {
  if (!s_enabled || fb == nullptr || fb->format != PIXFORMAT_RGB565 ||
      fb->buf == nullptr) {
    return;
  }

  DogDetectTarget boxes[kMaxBoxes];
  int count = 0;
  xSemaphoreTake(s_resMux, portMAX_DELAY);
  count = s_boxCount;
  memcpy(boxes, s_boxes, sizeof(boxes));
  xSemaphoreGive(s_resMux);

  if (count <= 0) {
    return;
  }

  auto *pixels = reinterpret_cast<uint16_t *>(fb->buf);
  // Bright green in RGB565 host order.
  const uint16_t color = 0x07E0;
  for (int i = 0; i < count; i++) {
    if (!boxes[i].valid) {
      continue;
    }
    drawRectRgb565(pixels, static_cast<int>(fb->width),
                   static_cast<int>(fb->height), boxes[i].x1, boxes[i].y1,
                   boxes[i].x2, boxes[i].y2, color);
  }
}

static void detectTask(void * /*arg*/) {
  Serial.println("dog: task start (core 1, paced)");
  while (true) {
    if (!s_enabled || !cameraCamReady() || !cameraCamDetectMode() ||
        s_model == nullptr || s_frameCopy == nullptr) {
      vTaskDelay(pdMS_TO_TICKS(50));
      continue;
    }

    const uint32_t t0 = millis();

    cameraCamLock();
    camera_fb_t *fb = cameraCamFbGet();
    uint16_t w = 0;
    uint16_t h = 0;
    size_t copyLen = 0;
    bool got = false;
    if (fb != nullptr && fb->format == PIXFORMAT_RGB565 && fb->buf != nullptr &&
        fb->len <= kQvgaRgb565Bytes) {
      w = fb->width;
      h = fb->height;
      copyLen = fb->len;
      memcpy(s_frameCopy, fb->buf, copyLen);
      got = true;
    }
    if (fb != nullptr) {
      cameraCamFbReturn(fb);
    }
    cameraCamUnlock();

    if (got && w > 0 && h > 0) {
      dl::image::img_t img = {};
      img.data = s_frameCopy;
      img.width = w;
      img.height = h;
      // OV3660 RGB565 via esp_camera on S3 is typically big-endian bytes.
      img.pix_type = dl::image::DL_IMAGE_PIX_TYPE_RGB565BE;

      std::list<dl::detect::result_t> &res = s_model->run(img);
      publishResults(res);
    }

    const uint32_t elapsed = millis() - t0;
    const uint32_t waitMs =
        (elapsed < kDetectIntervalMs) ? (kDetectIntervalMs - elapsed) : 10;
    vTaskDelay(pdMS_TO_TICKS(waitMs));
  }
}

void dogDetectSetEnabled(bool enabled) {
  if (enabled == s_enabled) {
    return;
  }

  if (enabled) {
    if (!cameraCamSetDetectMode(true)) {
      Serial.println("dog: failed to enter RGB565 mode");
      return;
    }
    s_enabled = true;
    Serial.println("dog: enabled (RGB565 + boxes)");
  } else {
    // Pause inference first so the task stops grabbing RGB565 frames,
    // then switch to native JPEG.
    s_enabled = false;
    if (!cameraCamSetDetectMode(false)) {
      Serial.println("dog: failed to enter JPEG mode");
    }
    Serial.println("dog: disabled (native JPEG video)");
  }
}

bool dogDetectBegin(void) {
  if (s_started) {
    return true;
  }

  s_resMux = xSemaphoreCreateMutex();
  if (s_resMux == nullptr) {
    Serial.println("dog: res mutex failed");
    return false;
  }

  s_frameCopy = static_cast<uint8_t *>(
      heap_caps_malloc(kQvgaRgb565Bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (s_frameCopy == nullptr) {
    s_frameCopy = static_cast<uint8_t *>(malloc(kQvgaRgb565Bytes));
  }
  if (s_frameCopy == nullptr) {
    Serial.println("dog: frame copy alloc failed");
    return false;
  }

  // Load model at boot (lazy_load=false). 224 only.
  s_model = new DogDetect(DogDetect::ESPDET_PICO_224_224_DOG, false);
  if (s_model == nullptr) {
    Serial.println("dog: model alloc failed");
    return false;
  }
  if (s_model->get_raw_model(0) == nullptr) {
    Serial.println("dog: model load failed — detect disabled");
    delete s_model;
    s_model = nullptr;
    s_enabled = false;
    return false;
  }

  // Model loaded; stay disabled so boot remains JPEG HD until /api/detect.
  s_enabled = false;

  const BaseType_t ok = xTaskCreatePinnedToCore(
      detectTask, "dog_detect", 8192, nullptr, kDetectTaskPrio, &s_task, 1);
  if (ok != pdPASS) {
    Serial.println("dog: task create failed");
    return false;
  }

  s_started = true;
  Serial.printf("dog: DogDetect 224 ready (default off, every %lums)\n",
                (unsigned long)kDetectIntervalMs);
  return true;
}
