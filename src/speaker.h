#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  SPEAKER_STARTED = 0,
  SPEAKER_BUSY = 1,
  SPEAKER_NO_FILE = 2,
  SPEAKER_FAILED = 3,
} SpeakerStatus;

// Mount LittleFS (partition label "spiffs") and hold the amp in shutdown.
// Loads software volume from NVS (default 80).
void speakerBegin(void);

// Decode /sound.mp3 and play it 5 times. Returns immediately.
SpeakerStatus speakerPlay(void);

// Interrupt and permanently cancel in-progress play. Release of the stop
// button does not resume; call speakerPlay() to start again.
void speakerStop(void);

// Software volume 0–100 (PCM scale). Persisted in NVS.
int speakerGetVolume(void);
void speakerSetVolume(int percent);

#ifdef __cplusplus
}
#endif
