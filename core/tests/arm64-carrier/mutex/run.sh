#!/usr/bin/env bash
set -euo pipefail
mode=${1:?usage: run.sh qemu|qemu-trace|device BUILD_DIR}
out=$(realpath "${2:?}")
here=$(cd "$(dirname "$0")" && pwd)
log=$(mktemp)
trap 'rm -f "$log"' EXIT

case $mode in
  qemu)
    (cd "$out" && timeout -k 2 45 qemu-aarch64 -L /usr/aarch64-linux-gnu ./host-gnu) | tee "$log"
    ;;
  qemu-trace)
    (cd "$out" && timeout -k 2 45 qemu-aarch64 -strace -L /usr/aarch64-linux-gnu ./host-gnu) \
      2>"$out/mutex-qemu.strace" | tee "$log"
    python3 "$here/trace.py" "$log" "$out/mutex-qemu.strace"
    ;;
  device)
    "$here/../carrier-lifecycle/device.sh" "$out" | tee "$log"
    ;;
  *) exit 2 ;;
esac

# The loader's destructor verifies each pair of kernel TIDs. Require a mutex
# result for every real unload, so a baseline DSO cannot pass by accident.
awk '
  /^mutex .* slow_paths=2 updates=4 pi_initialized=[01]\r?$/ { pairs++ }
  /^waves=/ {
    for (i=1; i<=NF; i++) {
      if ($i ~ /^actual_unloads=/) {split($i, a, "="); expected = a[2]+0}
    }
  }
  /^RESULT=PASS\r?$/ { pass++ }
  END { exit !(pass == 1 && expected > 0 && pairs == expected) }
' "$log"
