#!/usr/bin/env bash
set -euo pipefail

release=r30-beta3
archive="android-ndk-$release-linux.zip"
sha=2698cca1e9f161048ecd84e1e70a556e1aa00b78409473d4c1e87969d40c3efc

curl --fail --silent --show-error --location --retry 3 \
  "https://dl.google.com/android/repository/$archive" -o "$RUNNER_TEMP/$archive"
printf '%s  %s\n' "$sha" "$RUNNER_TEMP/$archive" | sha256sum --check
unzip -q "$RUNNER_TEMP/$archive" -d "$RUNNER_TEMP"
rm -- "$RUNNER_TEMP/$archive"

ndk=$(ANDROID_NDK_HOME="$RUNNER_TEMP/android-ndk-$release" python3 scripts/target.py --ndk)
printf 'ANDROID_NDK_HOME=%s\n' "$ndk" >>"$GITHUB_ENV"
