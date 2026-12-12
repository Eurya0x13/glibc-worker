#!/usr/bin/env bash
# Link a single Host DSO. Upper layers may supply an adapter archive and classes.
set -euo pipefail
out=$1
ccndk=$2
jni_build="${GW_ANDROID_JNI_PROJECT:?}/build/$GW_ABI"
loader_build="${GW_DLOPEN_PROJECT:?}/build/$GW_ABI"
extra=()
if [[ $# == 4 ]]; then
  extra+=("$3")
elif [[ $# != 2 ]]; then
  exit 2
fi
"$ccndk" -shared -Wl,--no-undefined -Wl,-soname,libglibc_bridge.so \
  -Wl,--whole-archive "$jni_build/libgw_android_jni.a" \
  "${extra[@]}" "$loader_build/libgw_dlopen.a" \
  -Wl,--no-whole-archive "$GW_CORE_PROJECT/build/$GW_ABI/libglibc_worker_domains.a" \
  "$GW_CORE_PROJECT/build/$GW_ABI/libglibc_worker_core.a" \
  "$GW_CORE_PROJECT/build/ffi-android/$GW_ABI/lib/libffi.a" \
  -ldl -pthread -o "$out/libglibc_bridge.so"
rm -rf "$out/classes"
mkdir -p "$out/classes"
cp -R "$jni_build/classes/." "$out/classes/"
if [[ $# == 4 ]]; then
  cp -R "$4/." "$out/classes/"
fi
jar cf "$out/glibc-bridge-helpers.jar" -C "$out/classes" .
