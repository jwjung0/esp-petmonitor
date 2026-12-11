#!/usr/bin/env bash
# Compile, then upload only if compile succeeds.
# Usage: ./scripts/flash.sh dev|prod 1125h|2410c [mp3]
#   1125h / 2410c   firmware default radar at boot (also written to NVS)
#   mp3             also upload data/ (LittleFS), including sound.mp3
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

usage() {
  echo "Usage: ./scripts/flash.sh dev|prod 1125h|2410c [mp3]" >&2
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
  1125h|ld1125h|LD1125H)
    RADAR_LABEL="1125h"
    RADAR_DEFAULT="ld1125h"
    ;;
  2410c|ld2410c|LD2410C)
    RADAR_LABEL="2410c"
    RADAR_DEFAULT="ld2410c"
    ;;
  *) usage ;;
esac

ENV="app_s3_${MODE}_${RADAR_LABEL}"

UPLOAD_MP3=0
if [[ $# -eq 3 ]]; then
  case "$3" in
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

echo "==> Mode: $MODE  env: $ENV  radar: $RADAR_LABEL (boot default=$RADAR_DEFAULT)"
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

echo "==> Done. Boot radar default: $RADAR_DEFAULT"
