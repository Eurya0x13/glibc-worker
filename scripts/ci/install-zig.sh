#!/usr/bin/env bash
set -euo pipefail

version=0.16.0
arch=$(uname -m)
# Release tarballs and checksums from https://ziglang.org/download/index.json
case "$arch" in
  x86_64)
    sha=70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00
    ;;
  aarch64 | arm64)
    arch=aarch64
    sha=ea4b09bfb22ec6f6c6ceac57ab63efb6b46e17ab08d21f69f3a48b38e1534f17
    ;;
  *)
    printf 'Unsupported Zig runner architecture %s\n' "$arch" >&2
    exit 1
    ;;
esac

distribution="zig-$arch-linux-$version"
archive="$RUNNER_TEMP/$distribution.tar.xz"
curl --fail --silent --show-error --location --retry 3 \
  "https://ziglang.org/download/$version/$distribution.tar.xz" -o "$archive"
printf '%s  %s\n' "$sha" "$archive" | sha256sum --check
tar -xJf "$archive" -C "$RUNNER_TEMP"
printf '%s\n' "$RUNNER_TEMP/$distribution" >>"$GITHUB_PATH"
