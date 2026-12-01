#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void wifiHttpBegin(void);
void wifiHttpLoop(void);

// Serial / NVS Wi‑Fi credentials (no SoftAP portal).
void wifiHttpSetSsid(const char *ssid);
void wifiHttpSetPass(const char *pass);
void wifiHttpClearWifi(void);

#ifdef __cplusplus
}
#endif
