#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
runner=${1:?usage: run.sh qemu|device OUTPUT control|carrier}
out=$(realpath "${2:?}")
mode=${3:?}
case $mode in
  control | carrier) ;;
  *) exit 2 ;;
esac
cd "$out/$mode"
log=$(mktemp)
trap 'rm -f "$log"' EXIT
case $runner in
  qemu)
    ulimit -c 0
    timeout -k 2 45 qemu-aarch64 -L /usr/aarch64-linux-gnu ./host-gnu | tee "$log"
    ;;
  device)
    if [[ $mode == carrier ]]; then
      # Only the patched build may execute the streaming branch on a device.
      aarch64-linux-gnu-readelf -Ws libc.so.6 >"$log"
      grep -q ' __gw_trial_heap_state@@GLIBC_PRIVATE' "$log"
    fi
    "$here/../carrier-lifecycle/device.sh" "$PWD" libtrial_stream.so | tee "$log"
    ;;
  *) exit 2 ;;
esac
per_call=0
if [[ $mode == carrier ]]; then per_call=12; fi
[[ $(grep -c "^mod_stream owner=1 carriers=2 states_per_call=$per_call" "$log") == 16 ]]
grep -q '^RESULT=PASS' "$log"
