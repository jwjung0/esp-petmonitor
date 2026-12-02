#!/usr/bin/env bash
# Compile, then upload only if compile succeeds.
# Usage: ./scripts/flash.sh [mp3]
#   mp3   also upload data/ (LittleFS), including sound.mp3
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ENV="app_s3"
UPLOAD_MP3=0

if [[ $# -gt 1 ]]; then
  echo "Usage: ./scripts/flash.sh [mp3]" >&2
  exit 1
fi
if [[ $# -eq 1 ]]; then
  case "$1" in
    mp3|--mp3) UPLOAD_MP3=1 ;;
    *)
      echo "Usage: ./scripts/flash.sh [mp3]" >&2
      exit 1
      ;;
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

echo "==> Env: $ENV"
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
