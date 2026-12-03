#pragma once

// Fixed FastAPI ingest target (LAN). Prefer a DHCP-reserved host IP.
// Set per build env (app_s3_dev / app_s3_prod), or override at runtime:
//   backend_url=http://192.168.45.106:8120
#ifndef PETMONITOR_BACKEND_IP
#define PETMONITOR_BACKEND_IP ""
#endif

#ifndef PETMONITOR_BACKEND_PORT
#define PETMONITOR_BACKEND_PORT 8120
#endif

// When no fixed IP is configured (compile-time or NVS), browse _petmonitor._tcp
// for local Docker (`scripts/run.sh`). Set 0 to disable browse entirely.
#ifndef PETMONITOR_MDNS_FALLBACK
#define PETMONITOR_MDNS_FALLBACK 1
#endif
