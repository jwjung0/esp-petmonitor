#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <esp_camera.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  bool valid;
  float score;
  int x1;
  int y1;
  int x2;
  int y2;
  int cx;
  int cy;
} DogDetectTarget;

bool dogDetectBegin(void);

// Detect on: RGB565 + inference + boxes.
// Detect off: native JPEG video; inference paused.
void dogDetectSetEnabled(bool enabled);
bool dogDetectEnabled(void);

void dogDetectGetBest(DogDetectTarget *out);

// Draw last detection boxes onto an RGB565 frame (no-op if off / not RGB565).
void dogDetectDraw(camera_fb_t *fb);

#ifdef __cplusplus
}
#endif
