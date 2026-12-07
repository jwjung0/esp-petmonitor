#include "camera_cam.h"

#include "board_pins.h"

#include <Arduino.h>
#include <esp_camera.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

static bool s_ready = false;
static bool s_detectMode = false; // boot with JPEG HD (detect default off)
static SemaphoreHandle_t s_fbMux = nullptr;

bool cameraCamReady(void) { return s_ready; }

bool cameraCamDetectMode(void) { return s_detectMode; }

void cameraCamLock(void) {
  if (s_fbMux != nullptr) {
    xSemaphoreTake(s_fbMux, portMAX_DELAY);
  }
}

void cameraCamUnlock(void) {
  if (s_fbMux != nullptr) {
    xSemaphoreGive(s_fbMux);
  }
}

camera_fb_t *cameraCamFbGet(void) { return esp_camera_fb_get(); }

void cameraCamFbReturn(camera_fb_t *fb) {
  if (fb != nullptr) {
    esp_camera_fb_return(fb);
  }
}

static void applySensorTweaks(framesize_t frame_size, int jpeg_quality) {
  sensor_t *s = esp_camera_sensor_get();
  if (s == nullptr) {
    return;
  }
  s->set_framesize(s, frame_size);
  // Rewrite JPEG Q tables after framesize/PLL change.
  if (s->set_quality != nullptr) {
    s->set_quality(s, jpeg_quality);
  }
  // OV3660 is often flipped / saturated out of the box.
  if (s->id.PID == OV3660_PID) {
    s->set_vflip(s, 1);
    s->set_saturation(s, -2);
    // Keep AEC/AGC on (brightness). Fix rolling LED/AC bands (KR 60 Hz):
    // 0x3A00[5]=band on, [4]=0 forbids <1/120s exposure (default less-1-band
    // causes moving brightness stripes under PWM LEDs), [2]=night off.
    s->set_brightness(s, 1);
    s->set_contrast(s, 1);
    s->set_sharpness(s, 1);
    s->set_ae_level(s, 0); // Bump to 1 only if the scene is too dark

    // Cap max analog/digital gain to cut low-light grain (2 = 8x max gain)
    // s->set_gainceiling(s, (gainceiling_t)2);

    // Enable optical/pixel corrections for cleaner edges and less noise
    s->set_lenc(s, 1);
    s->set_bpc(s, 1);
    s->set_wpc(s, 1);

    if (s->set_reg != nullptr) {
      s->set_reg(s, 0x3A00, 0x34, 0x20);
      // Manual band = 60 Hz (0x3C01[7]=1, 0x3C00[2]=0 → not 50 Hz).
      s->set_reg(s, 0x3C01, 0x80, 0x80);
      s->set_reg(s, 0x3C00, 0x04, 0x00);
    }
    Serial.println("OV3660 60Hz banding filter on (AEC still auto)");
  }
}

static bool initCamera(pixformat_t pix, framesize_t frame_size) {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = CAM_PIN_D0;
  config.pin_d1 = CAM_PIN_D1;
  config.pin_d2 = CAM_PIN_D2;
  config.pin_d3 = CAM_PIN_D3;
  config.pin_d4 = CAM_PIN_D4;
  config.pin_d5 = CAM_PIN_D5;
  config.pin_d6 = CAM_PIN_D6;
  config.pin_d7 = CAM_PIN_D7;
  config.pin_xclk = CAM_PIN_XCLK;
  config.pin_pclk = CAM_PIN_PCLK;
  config.pin_vsync = CAM_PIN_VSYNC;
  config.pin_href = CAM_PIN_HREF;
  config.pin_sccb_sda = CAM_PIN_SIOD;
  config.pin_sccb_scl = CAM_PIN_SIOC;
  config.pin_pwdn = CAM_PIN_PWDN;
  config.pin_reset = CAM_PIN_RESET;
  config.xclk_freq_hz = 16000000; // 24 MHz slips PCLK into PSRAM on HD JPEG
  config.frame_size = frame_size;
  config.pixel_format = pix;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  // esp_camera: lower jpeg_quality = sharper JPEG (0–63). Used when JPEG mode.
  config.jpeg_quality = 10;
  config.fb_count = 2;

  if (psramFound()) {
    config.jpeg_quality = 6;
    config.fb_count = 3;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    Serial.println("PSRAM not found — camera may fail on N16R8");
    // No PSRAM: keep a modest JPEG size in DRAM.
    if (pix == PIXFORMAT_JPEG) {
      config.frame_size = FRAMESIZE_HVGA; // no PSRAM: stay modest
    }
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.fb_count = 1;
  }

  const esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", (unsigned)err);
    return false;
  }

  applySensorTweaks(config.frame_size, config.jpeg_quality);
  return true;
}

static framesize_t frameSizeForMode(bool detect_on) {
  // Detect needs QVGA RGB565 for the 224 model path.
  // Video-only uses HD (1280x720) native JPEG.
  return detect_on ? FRAMESIZE_QVGA : FRAMESIZE_HD;
}

bool cameraCamBegin(void) {
  s_ready = false;
  if (s_fbMux == nullptr) {
    s_fbMux = xSemaphoreCreateMutex();
  }

  // Detect defaults off → native JPEG HD for FastAPI pull / relay.
  s_detectMode = false;
  if (!initCamera(PIXFORMAT_JPEG, FRAMESIZE_HD)) {
    return false;
  }

  s_ready = true;
  Serial.println("Camera OK (OV3660 JPEG HD, video mode)");
  return true;
}

bool cameraCamSetDetectMode(bool detect_on) {
  if (!s_ready) {
    return false;
  }
  if (s_detectMode == detect_on) {
    return true;
  }

  cameraCamLock();

  // OV3660 in-place set_pixformat often leaves JPEG unable to deliver frames.
  // Always full reinit for a clean framebuffer layout + size.
  const pixformat_t wantPix = detect_on ? PIXFORMAT_RGB565 : PIXFORMAT_JPEG;
  const framesize_t wantSize = frameSizeForMode(detect_on);
  esp_camera_deinit();
  bool ok = initCamera(wantPix, wantSize);
  if (!ok) {
    Serial.println("camera reinit failed — restoring previous mode");
    ok = initCamera(s_detectMode ? PIXFORMAT_RGB565 : PIXFORMAT_JPEG,
                    frameSizeForMode(s_detectMode));
    cameraCamUnlock();
    return false;
  }

  // Verify at least one good frame before handing the camera back.
  bool got = false;
  for (int i = 0; i < 8; i++) {
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb != nullptr && fb->buf != nullptr && fb->len > 0) {
      esp_camera_fb_return(fb);
      got = true;
      break;
    }
    if (fb != nullptr) {
      esp_camera_fb_return(fb);
    }
    delay(40);
  }
  if (!got) {
    Serial.println("camera reinit: no frame — restoring previous mode");
    esp_camera_deinit();
    (void)initCamera(s_detectMode ? PIXFORMAT_RGB565 : PIXFORMAT_JPEG,
                     frameSizeForMode(s_detectMode));
    cameraCamUnlock();
    return false;
  }

  s_detectMode = detect_on;
  cameraCamUnlock();
  Serial.printf("Camera mode → %s\n",
                detect_on ? "RGB565 QVGA (detect)" : "JPEG HD (video)");
  return true;
}
