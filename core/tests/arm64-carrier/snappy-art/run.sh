#!/usr/bin/env bash
set -euo pipefail
: "${ANDROID_SERIAL:?select one ARM64 device}"
out=$(realpath "${1:?usage: run.sh BUILD_DIR}")
pkg=dev.glibcworker.snappy
device=(adb -s "$ANDROID_SERIAL")
sha=$(sha256sum "$out/probe.apk")
sha=${sha%% *}
log="$out/device-ownership.log"
printf 'local_sha256=%s\n' "$sha" >"$log"

installed_sha() {
  local package_path result
  package_path=$("${device[@]}" shell pm path "$pkg" | tr -d '\r') || return 1
  if [[ ! $package_path =~ ^package:(/[a-zA-Z0-9_.+=/~-]+/base\.apk)$ ]]; then
    echo "Expected one installed base.apk: $package_path" >&2
    return 1
  fi
  result=$("${device[@]}" shell sha256sum "${BASH_REMATCH[1]}" | tr -d '\r') || return 1
  if [[ ! $result =~ ^([a-f0-9]{64})[[:blank:]]+ ]]; then return 1; fi
  printf '%s\n' "${BASH_REMATCH[1]}"
}

installed=0
cleanup() {
  local rc=$? found uninstall
  trap - EXIT
  if ((installed)); then
    if found=$(installed_sha) && [[ $found == "$sha" ]]; then
      if uninstall=$("${device[@]}" uninstall "$pkg") && [[ ${uninstall%$'\r'} == Success ]]; then
        printf 'cleanup=uninstalled sha256=%s\n' "$found" | tee -a "$log"
      else
        echo 'cleanup=uninstall_failed' | tee -a "$log" >&2
        rc=1
      fi
    else
      echo 'cleanup=ownership_unverified' | tee -a "$log" >&2
      rc=1
    fi
  fi
  exit "$rc"
}

packages=$("${device[@]}" shell pm list packages "$pkg" | tr -d '\r')
if grep -Fxq "package:$pkg" <<<"$packages"; then
  echo 'setup=already_installed' | tee -a "$log" >&2
  exit 1
fi
trap cleanup EXIT
"${device[@]}" install --no-incremental --no-streaming -t "$out/probe.apk"
installed=1
found=$(installed_sha)
if [[ $found != "$sha" ]]; then
  echo "Installed APK digest differs: $found" >&2
  exit 1
fi
printf 'installed_sha256=%s\n' "$found" | tee -a "$log"

timeout -k 3 60 "${device[@]}" shell am instrument -w "$pkg/.Runner" | tee "$out/device.log"
result=$(tr -d '\r' <"$out/device.log")
expected='INSTRUMENTATION_RESULT: snappy=PASS decoded=7 exception=java.io.IOException error=FAILED_TO_UNCOMPRESS(5) callback=SnappyNative.throw_error retry=7 tls_checkpoints=4 unregistered=1 reaped=1 auto=guest found=3 stale=1'
grep -Fxq "$expected resident=0" <<<"$result" || grep -Fxq "$expected resident=1" <<<"$result"
grep -Fxq 'INSTRUMENTATION_CODE: -1' <<<"$result"
