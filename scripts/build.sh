#!/usr/bin/env bash
# Compile only (no upload).
# Usage: ./scripts/build.sh dev|prod 1125h|2410c
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

usage() {
  echo "Usage: ./scripts/build.sh dev|prod 1125h|2410c" >&2
  exit 1
}

if [[ $# -ne 2 ]]; then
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

echo "==> Mode: $MODE  env: $ENV  radar: $RADAR_LABEL (boot default=$RADAR_DEFAULT)"
echo "==> Compiling..."
if ! pio run -e "$ENV"; then
  echo "==> Compile failed." >&2
  exit 1
fi

echo "==> Build OK. Boot radar default: $RADAR_DEFAULT"
