#!/usr/bin/env bash
# Flash firmware, then open serial monitor.
# Usage: ./scripts/monitor.sh dev|prod 1125h|2410c [mp3]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

usage() {
  echo "Usage: ./scripts/monitor.sh dev|prod 1125h|2410c [mp3]" >&2
  exit 1
}

if [[ $# -lt 2 || $# -gt 3 ]]; then
  usage
fi

case "$1" in
  dev|prod) MODE="$1" ;;
  *) usage ;;
esac

case "$2" in
  1125h|ld1125h|LD1125H) RADAR_LABEL="1125h" ;;
  2410c|ld2410c|LD2410C) RADAR_LABEL="2410c" ;;
  *) usage ;;
esac

ENV="app_s3_${MODE}_${RADAR_LABEL}"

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
echo "    Radar live lines: RADAR ..."
pio device monitor -e "$ENV" --port "$PORT"
