#!/usr/bin/env bash
set -euo pipefail

source_dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$source_dir/../../.." && pwd)
base=$(realpath "${1:?original BambooLauncher ARM64 APK}")
experiment=$(realpath "${2:?embedded ARM64 test APK}")
fabric=$(realpath "${3:?Fabric Loader JAR}")
mkdir -p "${4:?output directory}"
out=$(realpath "$4")
fixture="$root/core/tests/arm64-carrier/snappy-hotspot"
sdk="${ANDROID_HOME:?set ANDROID_HOME}"
tools="$sdk/build-tools/36.0.0"
ndk="${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME}"
cc="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"

for name in libembeddedload.so libgw_jvm_jni.so; do
  unzip -p "$experiment" "lib/arm64-v8a/$name" >"$out/$name"
done

"$cc" -std=gnu17 -O2 -Wall -Wextra -Werror -shared -fPIC \
  -Wl,-z,max-page-size=16384 -Wl,--no-undefined \
  -I"${JAVA_HOME:?set JAVA_HOME}/include" -I"$JAVA_HOME/include/linux" \
  -I"$fixture" -I"$root/jvm-jni/include" -I"$root/android-jni/include" \
  -I"$root/bionic-dlopen/include" \
  "$source_dir/bridge.c" -L"$out" -lembeddedload -lgw_jvm_jni -llog \
  -o "$out/libgw_bamboo_experiment.so"

"$JAVA_HOME/bin/javac" --release 17 -d "$out" "$source_dir/GlibcWorker.java"
python3 "$source_dir/package.py" "$base" "$experiment" "$out" "$out/qa-unsigned.apk"
"$tools/zipalign" -P 16 -f 4 "$out/qa-unsigned.apk" "$out/qa-aligned.apk"

key=${GW_BAMBOO_QA_KEY:-$(dirname "$experiment")/local.jks}
"$tools/apksigner" sign --ks "$key" --ks-pass pass:android \
  --out "$out/bamboo-qa.apk" "$out/qa-aligned.apk"

mkdir -p "$out/mod-classes"
"$JAVA_HOME/bin/javac" --release 17 -cp "$fabric" -d "$out/mod-classes" \
  "$source_dir/SnappySession.java"
cp "$source_dir/fabric.mod.json" "$out/mod-classes/"
"$JAVA_HOME/bin/jar" --create --file "$out/snappy-exp-mod.jar" -C "$out/mod-classes" .
unzip -p "$experiment" assets/snappy.jar >"$out/bamboo-snappy-qa.jar"
