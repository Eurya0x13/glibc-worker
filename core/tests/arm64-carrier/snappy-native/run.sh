#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=$(realpath "${2:?usage: run.sh qemu|device OUTPUT}")
mode=${1:?}
cd "$out"
case $mode in
  qemu)
    timeout -k 2 45 qemu-aarch64 -d in_asm -D snappy-qemu.trace \
      -L /usr/aarch64-linux-gnu ./host-gnu | tee qemu.stdout
    python3 "$here/trace.py" "$out"
    ;;
  device)
    "$here/../carrier-lifecycle/device.sh" "$out" libtrial_snappy.so libm.so.6 | tee device.stdout
    ;;
  *) exit 2 ;;
esac
[[ $(grep -c '^snappy base=.*owner=1 carriers=2 good_per_call=3 bad_per_call=2' "$mode.stdout") == 16 ]]
grep -q '^RESULT=PASS' "$mode.stdout"
