#!/usr/bin/env bash
# Prepare JNI inputs; dependency builders and their caches are owned by core.
set -euo pipefail
project=$(cd "$(dirname "$0")/.." && pwd)
: "${GW_CORE_PROJECT:?Set the core project directory}"
ndk=$1
ccndk=$2
if [[ ${GW_DEPS_READY:-0} != 1 ]]; then
  "$GW_CORE_PROJECT/scripts/build-glibc.sh"
  "$GW_CORE_PROJECT/scripts/build-ffi.sh" "$ccndk"
fi
for file in "build/glibc-runtime/$GW_ABI/$GW_LOADER" \
  "build/glibc-runtime/$GW_ABI/libc.so.6" \
  "build/ffi-android/$GW_ABI/lib/libffi.a" "build/ffi-linux/$GW_ABI/lib/libffi.a"; do
  [[ -f $GW_CORE_PROJECT/$file ]] || {
    echo "Build dependency missing: $GW_CORE_PROJECT/$file" >&2
    exit 2
  }
done
include="$project/build/jni-include"
header="$ndk/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include/jni.h"
mkdir -p "$include"
# Host tests and other ABI builds may be reading this shared header.
if ! cmp -s "$header" "$include/jni.h"; then
  staged=$(mktemp "$include/jni.h.XXXXXXXX")
  trap 'rm -f "$staged"' EXIT
  install -m 644 "$header" "$staged"
  mv -f "$staged" "$include/jni.h"
fi
