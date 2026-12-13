#!/usr/bin/env bash
# Link the Android JNI bridge and loader into one Host DSO.
set -euo pipefail
out=$1
ccndk=$2
jni_build="${GW_ANDROID_JNI_PROJECT:?}/build/$GW_ABI"
loader_build="${GW_DLOPEN_PROJECT:?}/build/$GW_ABI"
[[ $# == 2 ]] || exit 2
"$ccndk" -shared -Wl,--no-undefined -Wl,-soname,libglibc_bridge.so \
  -Wl,--whole-archive "$jni_build/libgw_android_jni.a" \
  "$loader_build/libgw_dlopen.a" \
  -Wl,--no-whole-archive "$GW_CORE_PROJECT/build/$GW_ABI/libglibc_worker_domains.a" \
  "$GW_CORE_PROJECT/build/$GW_ABI/libglibc_worker_core.a" \
  "$GW_CORE_PROJECT/build/ffi-android/$GW_ABI/lib/libffi.a" \
  -ldl -pthread -o "$out/libglibc_bridge.so"
rm -rf "$out/classes"
mkdir -p "$out/classes"
cp -R "$jni_build/classes/." "$out/classes/"
jar cf "$out/glibc-bridge-helpers.jar" -C "$out/classes" .
