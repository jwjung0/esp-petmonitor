#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  RADAR_LD1125H_MODE_NONE = 0,
  RADAR_LD1125H_MODE_MOV = 1,
  RADAR_LD1125H_MODE_OCC = 2,
} RadarLd1125hMode;

typedef struct {
  RadarLd1125hMode mode;
  float distance_m;     // last UART distance
  float distance_raw_m; // same UART distance
  float str;            // signal strength when test_mode=1; else 0
  bool has_str;
  uint32_t last_ms; // millis() of last mov/occ line
} RadarLd1125hLive;

typedef struct {
  float rmax;
  float mth1;
  float mth2;
  float mth3;
  float clear_s; // ESP-local: hold presence after last detect (s)
  float mov_s;   // ESP-local: hold MOV before OCC (s)
  bool test_mode;
  bool valid; // true after radar get_all keys parsed
  uint32_t seq;
  uint32_t updated_ms;
} RadarLd1125hConfig;

bool radarLd1125hBegin(void);
// Hot-switch from web: open UART at last/default baud, no long probe.
bool radarLd1125hBeginQuick(void);
void radarLd1125hEnd(void);
void radarLd1125hPoll(void);
void radarLd1125hSendCmd(const char *cmd);

// Boot / USB "radar_check" — probes UART1, prints result.
bool radarLd1125hCheck(void);

// Live view (clearance + movement timers applied).
void radarLd1125hGetLive(RadarLd1125hLive *out);
void radarLd1125hGetConfig(RadarLd1125hConfig *out);

void radarLd1125hRequestGetAll(void);

// Apply rmax/mth*/test_mode to module (+ save if requested). clear_s/mov_s → ESP NVS.
void radarLd1125hApplyConfig(float rmax, float mth1, float mth2, float mth3,
                             float clear_s, float mov_s, bool test_mode,
                             bool saveModule);

int radarLd1125hFormatLiveJson(char *buf, size_t bufLen);
int radarLd1125hFormatConfigJson(char *buf, size_t bufLen);

#ifdef __cplusplus
}
#endif
