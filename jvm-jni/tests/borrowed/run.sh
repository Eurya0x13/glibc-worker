#!/usr/bin/env bash
set -euo pipefail

abi=${1:?Usage: run.sh ABI SERIAL APK OUTPUT}
serial=${2:?Set the Android device serial}
apk=${3:?Set the SDK test APK}
output=${4:?Set the report directory}
package=dev.glibcworker.borrowed
adb_command=("${ADB:-adb}" -s "$serial")
limit=${GW_BORROWED_TEST_TIMEOUT:-120}

mkdir -p "$output"
[[ $("${adb_command[@]}" shell getprop ro.product.cpu.abi | tr -d '\r') == "$abi" ]]
if "${adb_command[@]}" shell pm path "$package" | grep -q '^package:'; then
  echo "An existing $package installation is present on $serial" >&2
  exit 2
fi

"${adb_command[@]}" install --no-incremental "$apk"
cleanup() {
  "${adb_command[@]}" exec-out run-as "$package" cat files/native.log \
    >"$output/native.log" 2>&1 || true
  "${adb_command[@]}" logcat -d -b crash -t 200 \
    >"$output/crash.log" 2>&1 || true
  "${adb_command[@]}" uninstall "$package" >"$output/uninstall.log" 2>&1
}
trap cleanup EXIT

instrument_args=()
if [[ ${GW_ZSTD_JNI_GUARDED_COPY:-0} == 1 ]]; then
  instrument_args=(-e zstd_jni_guarded_copy 1)
fi
timeout "$limit" "${adb_command[@]}" shell am instrument -r -w "${instrument_args[@]}" "$package/.Runner" \
  | tr -d '\r' | tee "$output/instrumentation.log"
grep -q '^INSTRUMENTATION_RESULT: borrowed_sdk=PASS pid=' "$output/instrumentation.log"
grep -q '^INSTRUMENTATION_CODE: -1$' "$output/instrumentation.log"
