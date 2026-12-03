#!/usr/bin/env bash
# Compile, then upload only if compile succeeds.
# Usage: ./scripts/flash.sh dev|prod [mp3]
#   mp3   also upload data/ (LittleFS), including sound.mp3
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

usage() {
  echo "Usage: ./scripts/flash.sh dev|prod [mp3]" >&2
  exit 1
}

if [[ $# -lt 1 || $# -gt 2 ]]; then
  usage
fi

case "$1" in
  dev) ENV="app_s3_dev" ;;
  prod) ENV="app_s3_prod" ;;
  *) usage ;;
esac

UPLOAD_MP3=0
if [[ $# -eq 2 ]]; then
  case "$2" in
    mp3|--mp3) UPLOAD_MP3=1 ;;
    *) usage ;;
  esac
fi

# Native USB-JTAG/CDC enumerates as cu.usbmodem*; never pick usbserial-* (other ESP32).
resolve_usbmodem_port() {
  local ports=()
  # shellcheck disable=SC2206
  ports=(/dev/cu.usbmodem*)
  if [[ ${#ports[@]} -eq 0 || ${ports[0]} == '/dev/cu.usbmodem*' ]]; then
    return 1
  fi
  printf '%s\n' "${ports[0]}"
}

echo "==> Mode: $1  env: $ENV"
echo "==> Compiling..."
if ! pio run -e "$ENV"; then
  echo "==> Compile failed — skip upload." >&2
  exit 1
fi

PORT="$(resolve_usbmodem_port || true)"
if [[ -z "${PORT}" ]]; then
  echo "==> No /dev/cu.usbmodem* found. Plug in the board (USB-JTAG) and retry." >&2
  exit 1
fi

echo "==> Compile OK — uploading via $PORT ..."
pio run -e "$ENV" -t upload --upload-port "$PORT"

if [[ "$UPLOAD_MP3" -eq 1 ]]; then
  echo "==> Uploading data/ (LittleFS, sound.mp3) via $PORT ..."
  pio run -e "$ENV" -t uploadfs --upload-port "$PORT"
fi

echo "==> Done."
