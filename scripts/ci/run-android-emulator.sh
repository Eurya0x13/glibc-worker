#!/usr/bin/env bash
set -euo pipefail

if (($# < 2)); then
  printf 'Usage: %s RESULTS COMMAND [ARGS...]\n' "$0" >&2
  exit 2
fi

results=$1
shift

avd=glibc-worker-ci
sdk_tools="$ANDROID_HOME/cmdline-tools/latest/bin"
emulator="$ANDROID_HOME/emulator/emulator"
export PATH="$ANDROID_HOME/platform-tools:$PATH"
export ANDROID_AVD_HOME="$RUNNER_TEMP/avd"
export ANDROID_SERIAL=emulator-5554

mkdir -p "$results" "$ANDROID_AVD_HOME"
printf 'no\n' | "$sdk_tools/avdmanager" create avd --name "$avd" \
  --package 'system-images;android-36;google_apis;x86_64' \
  --path "$ANDROID_AVD_HOME/$avd.avd"
"$emulator" -list-avds | grep -Fx -- "$avd"
if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
  sudo chgrp "$(id -gn)" /dev/kvm
  sudo chmod g+rw /dev/kvm
fi

adb start-server
"$emulator" -avd "$avd" -port 5554 -memory 3072 \
  -no-window -no-snapshot -no-audio -no-boot-anim -gpu swiftshader -accel on \
  >"$results/emulator.log" 2>&1 &
emulator_pid=$!

finish() {
  local status=$?
  if ((status != 0)); then
    tail -n 80 "$results/emulator.log" >&2
  fi
  if [[ $(timeout 5 adb get-state 2>/dev/null) == device ]]; then
    timeout 20 adb logcat -d >"$results/logcat.txt" 2>&1 || true
  fi
  kill "$emulator_pid" 2>/dev/null || true
  wait "$emulator_pid" 2>/dev/null || true
}
trap finish EXIT

boot_deadline=$((SECONDS + 300))
until [[ $(timeout 10 adb shell getprop sys.boot_completed 2>/dev/null | tr -d '\r') == 1 ]]; do
  if ! kill -0 "$emulator_pid" 2>/dev/null; then
    echo 'Android emulator stopped before booting' >&2
    exit 1
  fi
  if ((SECONDS >= boot_deadline)); then
    echo 'Android emulator did not finish booting' >&2
    exit 1
  fi
  sleep 2
done

adb shell wm dismiss-keyguard
"$@"
