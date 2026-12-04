#!/usr/bin/env bash
set -euo pipefail
: "${ANDROID_SERIAL:?select the ARM64 device}"
input=${1:?usage: device.sh BUILD_DIR baseline-or-guarded}
profile=${2:?}
[[ $profile == baseline || $profile == guarded ]]
extra=${3:-}
[[ -z $extra || $extra == preowned64 ]]
remote=$(adb shell mktemp -d /data/local/tmp/gw-host-tp.XXXXXXXX | tr -d '\r')
[[ $remote =~ ^/data/local/tmp/gw-host-tp\.[a-zA-Z0-9]+$ ]]
trap 'adb shell rm -rf "$remote"' EXIT
files=(host owner early.so late.so ld-linux-aarch64.so.1 libc.so.6)
for file in "${files[@]}"; do adb push "$input/$file" "$remote/$file" >&2; done
adb shell chmod 700 "$remote/host" "$remote/owner"
adb shell "cd $remote && ./host $profile $extra"
