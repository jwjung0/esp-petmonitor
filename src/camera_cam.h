#pragma once

#include <stdbool.h>

#include <esp_camera.h>

#ifdef __cplusplus
extern "C" {
#endif

bool cameraCamBegin(void);
bool cameraCamReady(void);

void cameraCamLock(void);
void cameraCamUnlock(void);

// detect_on=true  → RGB565 QVGA (inference + boxes via frame2jpg)
// detect_on=false → native JPEG HD 1280x720 (passthrough MJPEG; boot default)
bool cameraCamSetDetectMode(bool detect_on);
bool cameraCamDetectMode(void);

camera_fb_t *cameraCamFbGet(void);
void cameraCamFbReturn(camera_fb_t *fb);

#ifdef __cplusplus
}
#endif
