#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void radarPushBegin(void);
void radarPushPoll(void);

// Persist backend base URL (e.g. http://192.168.1.10:8120) to NVS.
void radarPushSetBackendUrl(const char *url);
// Optional shared token matching FastAPI RADAR_PUSH_TOKEN.
void radarPushSetToken(const char *token);
void radarPushClear(void);

#ifdef __cplusplus
}
#endif
