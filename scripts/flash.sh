#!/usr/bin/env bash
# Compile, then upload only if compile succeeds.
# Usage: ./scripts/flash.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ENV="app_s3"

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
echo "==> Done."
