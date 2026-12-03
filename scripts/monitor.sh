#!/usr/bin/env bash
# Flash firmware, then open serial monitor.
# Usage: ./scripts/monitor.sh [mp3]
#   mp3   also upload data/ (passed through to flash.sh)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ENV="app_s3"

"$ROOT/scripts/flash.sh" "$@"

resolve_usbmodem_port() {
  local ports=()
  # shellcheck disable=SC2206
  ports=(/dev/cu.usbmodem*)
  if [[ ${#ports[@]} -eq 0 || ${ports[0]} == '/dev/cu.usbmodem*' ]]; then
    return 1
  fi
  printf '%s\n' "${ports[0]}"
}

PORT="$(resolve_usbmodem_port || true)"
if [[ -z "${PORT}" ]]; then
  echo "==> No /dev/cu.usbmodem* after flash; open monitor manually." >&2
  exit 1
fi

echo "==> Opening serial monitor on $PORT (Ctrl+C to quit)..."
echo "    Wi‑Fi: wifi_ssid= / wifi_pass=   stream: http://petmonitor.local:81/stream"
pio device monitor -e "$ENV" --port "$PORT"
