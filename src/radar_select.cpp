#include "radar_select.h"

#include "radar_ld1125h.h"
#include "radar_ld2410c.h"

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>

static const char *kNvsNs = "radar";
static const char *kNvsKey = "radar_type";

static RadarType s_type = RADAR_TYPE_LD1125H;
static bool s_active = false;

const char *radarSelectTypeName(RadarType type) {
  switch (type) {
  case RADAR_TYPE_LD2410C:
    return "ld2410c";
  case RADAR_TYPE_LD1125H:
  default:
    return "ld1125h";
  }
}

bool radarSelectParseType(const char *name, RadarType *out) {
  if (name == nullptr || out == nullptr) {
    return false;
  }
  if (strcmp(name, "ld1125h") == 0 || strcmp(name, "LD1125H") == 0) {
    *out = RADAR_TYPE_LD1125H;
    return true;
  }
  if (strcmp(name, "ld2410c") == 0 || strcmp(name, "LD2410C") == 0) {
    *out = RADAR_TYPE_LD2410C;
    return true;
  }
  return false;
}

RadarType radarSelectGetType(void) { return s_type; }

static const char *compileDefaultName(void) {
#ifdef PETMONITOR_RADAR_DEFAULT
  return PETMONITOR_RADAR_DEFAULT;
#else
  return "ld1125h";
#endif
}

static RadarType loadTypeFromNvs(void) {
  Preferences prefs;
  prefs.begin(kNvsNs, true);
  String v = prefs.getString(kNvsKey, compileDefaultName());
  prefs.end();
  RadarType t = RADAR_TYPE_LD1125H;
  (void)radarSelectParseType(v.c_str(), &t);
  return t;
}

static void saveTypeToNvs(RadarType type) {
  Preferences prefs;
  prefs.begin(kNvsNs, false);
  prefs.putString(kNvsKey, radarSelectTypeName(type));
  prefs.end();
}

static void endActive(void) {
  if (!s_active) {
    return;
  }
  if (s_type == RADAR_TYPE_LD2410C) {
    radarLd2410cEnd();
  } else {
    radarLd1125hEnd();
  }
  s_active = false;
}

static bool beginActive(bool quick) {
  bool ok;
  if (s_type == RADAR_TYPE_LD2410C) {
    ok = quick ? radarLd2410cBeginQuick() : radarLd2410cBegin();
  } else {
    ok = quick ? radarLd1125hBeginQuick() : radarLd1125hBegin();
  }
  s_active = true;
  return ok;
}

bool radarSelectBegin(void) {
#ifdef PETMONITOR_RADAR_DEFAULT
  // Flashed with ./scripts/flash.sh … 1125h|2410c — force that type at boot.
  RadarType flashed = RADAR_TYPE_LD1125H;
  if (radarSelectParseType(PETMONITOR_RADAR_DEFAULT, &flashed)) {
    s_type = flashed;
    saveTypeToNvs(s_type);
    Serial.printf("radar select: %s (flash default)\n",
                  radarSelectTypeName(s_type));
  } else {
    s_type = loadTypeFromNvs();
    Serial.printf("radar select: %s\n", radarSelectTypeName(s_type));
  }
#else
  s_type = loadTypeFromNvs();
  Serial.printf("radar select: %s\n", radarSelectTypeName(s_type));
#endif
  return beginActive(false);
}

void radarSelectPoll(void) {
  if (!s_active) {
    return;
  }
  if (s_type == RADAR_TYPE_LD2410C) {
    radarLd2410cPoll();
  } else {
    radarLd1125hPoll();
  }
}

bool radarSelectCheck(void) {
  if (s_type == RADAR_TYPE_LD2410C) {
    return radarLd2410cCheck();
  }
  return radarLd1125hCheck();
}

bool radarSelectSetType(RadarType type) {
  if (s_active && type == s_type) {
    return true;
  }
  Serial.printf("radar select switch -> %s\n", radarSelectTypeName(type));
  endActive();
  s_type = type;
  saveTypeToNvs(type);
  delay(50);
  // Quick path: HTTP handler must not block on multi-second UART probes.
  (void)beginActive(true);
  return true;
}

int radarSelectFormatLiveJson(char *buf, size_t bufLen) {
  if (s_type == RADAR_TYPE_LD2410C) {
    return radarLd2410cFormatLiveJson(buf, bufLen);
  }
  return radarLd1125hFormatLiveJson(buf, bufLen);
}

int radarSelectFormatConfigJson(char *buf, size_t bufLen) {
  if (s_type == RADAR_TYPE_LD2410C) {
    return radarLd2410cFormatConfigJson(buf, bufLen);
  }
  return radarLd1125hFormatConfigJson(buf, bufLen);
}

bool radarSelectReadConfig(void) {
  if (s_type == RADAR_TYPE_LD2410C) {
    return radarLd2410cReadConfig();
  }
  radarLd1125hRequestGetAll();
  // Drain ACK / get_all lines briefly so cache updates.
  const uint32_t t0 = millis();
  while ((millis() - t0) < 500) {
    radarLd1125hPoll();
    delay(1);
  }
  return true;
}
