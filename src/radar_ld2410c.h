#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RADAR_LD2410C_GATES 9

typedef struct {
  bool ok; // false when UART timed out (no frame ~3 s)
  uint8_t status; // 0 none, 1 moving, 2 stationary, 3 both, 4..6 noise cal
  uint16_t moving_cm;
  uint8_t moving_energy;
  uint16_t stationary_cm;
  uint8_t stationary_energy;
  uint16_t detect_cm;
  uint8_t moving_gates[RADAR_LD2410C_GATES];
  uint8_t stationary_gates[RADAR_LD2410C_GATES];
  uint8_t light;
  uint8_t out;
  bool engineering;
  uint32_t last_ms;
  uint32_t frame_count;
} RadarLd2410cLive;

typedef struct {
  bool valid;
  uint8_t max_gate; // module N (usually 8)
  uint8_t max_moving_gate; // 1..8
  uint8_t max_stationary_gate; // 1..8
  uint8_t moving_sensitivity[RADAR_LD2410C_GATES]; // 0..100
  uint8_t stationary_sensitivity[RADAR_LD2410C_GATES];
  uint16_t unoccupied_s;
  float resolution_m; // 0.2 or 0.75
  bool engineering;
  uint32_t updated_ms;
} RadarLd2410cConfig;

bool radarLd2410cBegin(void);
// Hot-switch from web: open UART @ 256000, skip long probe / config dance.
bool radarLd2410cBeginQuick(void);
void radarLd2410cEnd(void);
void radarLd2410cPoll(void);
bool radarLd2410cCheck(void);

void radarLd2410cGetLive(RadarLd2410cLive *out);
void radarLd2410cGetConfig(RadarLd2410cConfig *out);

// Status string for JSON (static storage; not for free()).
const char *radarLd2410cStatusName(uint8_t status);

// Read params from module into cached config (enters/leaves config mode).
bool radarLd2410cReadConfig(void);

// Apply present fields. resolution_changed triggers module restart + eng mode.
bool radarLd2410cApplyConfig(uint8_t max_moving_gate, uint8_t max_stationary_gate,
                             uint16_t unoccupied_s,
                             const uint8_t moving_sens[RADAR_LD2410C_GATES],
                             const uint8_t stationary_sens[RADAR_LD2410C_GATES],
                             float resolution_m, bool set_resolution,
                             bool engineering, bool set_engineering,
                             char *err, size_t errLen);

bool radarLd2410cRestart(void);
bool radarLd2410cStartNoiseCal(char *err, size_t errLen);
// Poll noise cal; returns true when finished (success or fail settled).
bool radarLd2410cPollNoiseCal(uint16_t *state_out);

// Fill a JSON object string for one live sample (no wrapping {}).
// Returns bytes written (excluding NUL), or -1 on error.
int radarLd2410cFormatLiveJson(char *buf, size_t bufLen);
int radarLd2410cFormatConfigJson(char *buf, size_t bufLen);

#ifdef __cplusplus
}
#endif
