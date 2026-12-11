#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  RADAR_TYPE_LD1125H = 0,
  RADAR_TYPE_LD2410C = 1,
} RadarType;

RadarType radarSelectGetType(void);
const char *radarSelectTypeName(RadarType type);
bool radarSelectParseType(const char *name, RadarType *out);

// Load type from NVS (default LD1125H) and begin that driver.
bool radarSelectBegin(void);
void radarSelectPoll(void);
bool radarSelectCheck(void);

// Persist type, end current driver, begin the other. No-op if same type.
bool radarSelectSetType(RadarType type);

int radarSelectFormatLiveJson(char *buf, size_t bufLen);
int radarSelectFormatConfigJson(char *buf, size_t bufLen);
bool radarSelectReadConfig(void);

#ifdef __cplusplus
}
#endif
