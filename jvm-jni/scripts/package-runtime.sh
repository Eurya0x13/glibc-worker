#!/usr/bin/env bash
# Compose the legacy single-DSO/JAR distribution for a JVM embedder.
set -euo pipefail
project=$(cd "$(dirname "$0")/.." && pwd)
out=$1
ccndk=$2
: "${GW_CORE_PROJECT:?Set the core project directory}"
: "${GW_ANDROID_JNI_PROJECT:?Set the public JNI project directory}"
: "${GW_DLOPEN_PROJECT:?Set the C loader project directory}"
jvm_build="$project/build/$GW_ABI"
"$GW_ANDROID_JNI_PROJECT/scripts/package-bridge.sh" "$out" "$ccndk" \
  "$jvm_build/libgw_jvm_jni.a" "$jvm_build/classes"
cp "$project/include/jvm_adapter.h" "$out/include/"
