#!/usr/bin/env bash
set -euo pipefail
: "${ANDROID_SERIAL:?select the ARM64 test device}"
input=${1:?usage: device.sh BUILD_DIR [keys|compat]}
case ${2:-legacy} in
  legacy) tests='./host && ./host poison' ;;
  keys) tests='./host keys && ./host keys-poison' ;;
  compat) tests='./host compat && ./host keys-poison' ;;
  *) exit 2 ;;
esac
remote=$(adb shell mktemp -d /data/local/tmp/gw-tp-life.XXXXXXXX | tr -d '\r')
[[ $remote =~ ^/data/local/tmp/gw-tp-life\.[a-zA-Z0-9]+$ ]]
trap 'adb shell rm -rf "$remote"' EXIT
for f in host owner dtors.so libc.so.6 ld-linux-aarch64.so.1 libstdc++.so.6 libm.so.6 libgcc_s.so.1; do
  adb push "$input/$f" "$remote/$f" >&2
done
if [[ ${2:-legacy} == compat ]]; then
  adb push "$input/locale" "$remote/" >&2
fi
adb shell "cd $remote && chmod 700 host owner && $tests"
