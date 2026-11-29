#!/usr/bin/env bash
# Flash firmware, then open serial monitor.
# Usage: ./scripts/monitor.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ENV="app_s3"

"$ROOT/scripts/flash.sh"

echo "==> Opening serial monitor (Ctrl+C to quit)..."
echo "    SoftAP HomeCam — http://192.168.4.1/"
pio device monitor -e "$ENV"
