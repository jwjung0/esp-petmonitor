#include "camera_cam.h"

#include "board_pins.h"

#include <Arduino.h>
#include <esp_camera.h>

static bool s_ready = false;

bool cameraCamReady(void) { return s_ready; }

bool cameraCamBegin(void) {
  s_ready = false;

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
  config.xclk_freq_hz = 20000000;
  config.frame_size = FRAMESIZE_QVGA;
  config.pixel_format = PIXFORMAT_JPEG;
  config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  // esp_camera: lower jpeg_quality = sharper JPEG (0–63).
  config.jpeg_quality = 10;
  config.fb_count = 2;

  if (psramFound()) {
    config.jpeg_quality = 8;
    config.fb_count = 2;
    config.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    Serial.println("PSRAM not found — camera may fail on N16R8");
    config.frame_size = FRAMESIZE_SVGA;
    config.fb_location = CAMERA_FB_IN_DRAM;
    config.fb_count = 1;
  }

  const esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", (unsigned)err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s != nullptr) {
    s->set_framesize(s, FRAMESIZE_QVGA);
    // OV3660 is often flipped / saturated out of the box.
    if (s->id.PID == OV3660_PID) {
      s->set_vflip(s, 1);
      s->set_brightness(s, 1);
      s->set_saturation(s, -2);
      // Keep AEC/AGC on (brightness). Fix rolling LED/AC bands (KR 60 Hz):
      // 0x3A00[5]=band on, [4]=0 forbids <1/120s exposure (default less-1-band
      // causes moving brightness stripes under PWM LEDs), [2]=night off.
      if (s->set_reg != nullptr) {
        s->set_reg(s, 0x3A00, 0x34, 0x20);
        // Manual band = 60 Hz (0x3C01[7]=1, 0x3C00[2]=0 → not 50 Hz).
        s->set_reg(s, 0x3C01, 0x80, 0x80);
        s->set_reg(s, 0x3C00, 0x04, 0x00);
      }
      Serial.println("OV3660 60Hz banding filter on (AEC still auto)");
    }
  }

  s_ready = true;
  Serial.println("Camera OK (OV3660 JPEG QVGA)");
  return true;
}
