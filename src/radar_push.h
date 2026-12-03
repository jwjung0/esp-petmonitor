#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void radarPushBegin(void);
void radarPushPoll(void);

// Persist fixed backend base URL (e.g. http://192.168.45.10:8120) to NVS.
// Dotted IPv4 only — no DNS / .local.
void radarPushSetBackendUrl(const char *url);
// Optional shared token matching FastAPI RADAR_PUSH_TOKEN (X-Petcam-Token).
void radarPushSetToken(const char *token);
// Clear NVS override/cache; falls back to compile-time PETMONITOR_BACKEND_IP
// or mDNS browse when PETMONITOR_MDNS_FALLBACK is enabled.
void radarPushClear(void);

#ifdef __cplusplus
}
#endif
