#!/usr/bin/env bash
set -euo pipefail
: "${ANDROID_SERIAL:?select one ARM64 device}"
out=${1:?usage: device.sh BUILD_DIR [extra-soname...]}
shift
remote=$(adb shell mktemp -d /data/local/tmp/gw-carrier-batches.XXXXXXXX | tr -d '\r')
[[ $remote =~ ^/data/local/tmp/gw-carrier-batches\.[a-zA-Z0-9]+$ ]]
trap 'adb shell rm -rf "$remote"' EXIT
for file in host owner first.so second.so libc.so.6 ld-linux-aarch64.so.1 "$@"; do
  [[ $file =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ && -f $out/$file ]]
  adb push "$out/$file" "$remote/$file" >&2
done
adb push "$out/pads" "$remote/" >&2
adb shell chmod 700 "$remote/host" "$remote/owner"
adb shell "cd $remote && ./host"
