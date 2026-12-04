#!/usr/bin/env bash
set -euo pipefail

if [[ $# -lt 4 ]]; then
  printf 'Usage: %s ABI DEVICE APK OUTPUT [device.py options...]\n' "$0" >&2
  exit 2
fi

fixture=$(cd "$(dirname "$0")" && pwd)
abi=$1 serial=$2 apk=$3 output=$4
shift 4
status=0

for probe in absolute logical bundled zstd lz4 \
  fault-bus fault-ill fault-segv fault-trap fault-sys fault-fpe \
  wait compat recovery worker-async host-signal java-compiled java-interpreted; do
  case "$probe" in
    absolute | logical | bundled | zstd | lz4) args=(--mode "$probe") ;;
    fault-*) args=(--mode bundled --carrier-fault "${probe#fault-}") ;;
    worker-async) args=(--mode worker-async) ;;
    host-signal) args=(--mode bundled --carrier-signal) ;;
    java-*) args=(--mode bundled --carrier-java "${probe#java-}") ;;
    *) args=(--mode bundled "--carrier-$probe") ;;
  esac
  if ! python3 "$fixture/device.py" --abi "$abi" --serial "$serial" \
    --apk "$apk" --output "$output/$probe" "${args[@]}" "$@"; then
    status=1
  fi
done

exit "$status"
