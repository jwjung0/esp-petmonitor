#!/usr/bin/env bash
# Compile only (no upload).
# Usage: ./scripts/build.sh dev|prod
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

usage() {
  echo "Usage: ./scripts/build.sh dev|prod" >&2
  exit 1
}

if [[ $# -ne 1 ]]; then
  usage
fi

case "$1" in
  dev) ENV="app_s3_dev" ;;
  prod) ENV="app_s3_prod" ;;
  *) usage ;;
esac

echo "==> Mode: $1  env: $ENV"
echo "==> Compiling..."
if ! pio run -e "$ENV"; then
  echo "==> Compile failed." >&2
  exit 1
fi

echo "==> Build OK."
