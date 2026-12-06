#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
variant=$(realpath "${1:?usage: build.sh CARRIER_VARIANT SNAPPY_JAR OUTPUT}")
jar=$(realpath "${2:?}")
out=$(realpath -m "${3:?}")
jdk=${JAVA_HOME:-$(dirname "$(dirname "$(realpath "$(command -v javac)")")")}
sdk=${ANDROID_HOME:?}/platforms/android-36/android.jar
tools="$ANDROID_HOME/build-tools/36.0.0"
cc="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
prefix=${GW_DLOPEN_PREFIX:-"$core/../bionic-dlopen/build/arm64-v8a/install"}
core_prefix=${GW_CORE_PREFIX:-"$core/build/arm64-v8a/install"}
core_headers="$core_prefix/include/glibc-worker/core"
stage="$out/lib/arm64-v8a"
mkdir -p "$stage" "$out"/{classes,desktop,dex}
[[ $(sha256sum "$jar" | cut -d' ' -f1) == 1c03ce77b3f2e926c25a952612e372404d80bc88c6c8052bede964804fabd732 ]]

unzip -p "$jar" org/xerial/snappy/native/Linux/aarch64/libsnappyjava.so >"$stage/libtrial_snappy.so"
[[ $(sha256sum "$stage/libtrial_snappy.so" | cut -d' ' -f1) == d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54 ]]
aarch64-linux-gnu-readelf -Ws "$stage/libtrial_snappy.so" >"$out/snappy.symbols"
if grep -q ' JNI_OnLoad$' "$out/snappy.symbols"; then exit 1; fi

unzip -p "$jar" org/xerial/snappy/native/Linux/x86_64/libsnappyjava.so >"$out/desktop/libsnappyjava.so"
[[ $(sha256sum "$out/desktop/libsnappyjava.so" | cut -d' ' -f1) == 1b6b9db29b2603be5bb69bf76af473731499a92db3defab605ef98d4656583e4 ]]
cc -O2 -Wall -Wextra -Werror -fPIC -shared -I"$jdk/include" -I"$jdk/include/linux" \
  "$here/address.c" -o "$out/desktop/libaddress.so"
"$jdk/bin/javac" --release 11 -classpath "$jar" -d "$out/desktop" "$here/Payload.java"
"$jdk/bin/java" -Xcheck:jni -classpath "$out/desktop:$jar" dev.glibcworker.snappy.Payload \
  "$out/desktop/libsnappyjava.so" "$out/desktop/libaddress.so" | tee "$out/desktop.log"

fixture="$core/tests/embedded-jni"
opts=(-std=gnu17 -O2 -ffixed-x18 -Wall -Wextra -Werror
  -I"$fixture" -I"$core_headers" -I"$core/src/domain" -I"$core/src/runtime")
aarch64-linux-gnu-gcc "${opts[@]}" -fPIE -pie "$fixture/owner.c" \
  "$core_prefix/lib/libglibc_worker_borrowed_owner_gnu.a" -Wl,-z,now -ldl \
  -o "$stage/libtrial_service.so"
aarch64-linux-gnu-strip --strip-debug "$variant/libm.so.6" -o "$stage/libtrial_m.so"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/libc.so" -o "$stage/libtrial_libc.so"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/elf/ld.so" -o "$stage/libtrial_loader.so"
cp "$prefix/lib/libgw_dlopen.so" "$stage/libgw_dlopen.so"
"$cc" "${opts[@]}" -fPIC -shared "$here/host.c" "$here/sdk.c" "$here/address.c" \
  "$core_prefix/lib/libglibc_worker_core.a" -I"$prefix/include/glibc-worker/bionic-dlopen" \
  -L"$stage" -lgw_dlopen -Wl,-z,defs -ldl -llog -o "$stage/libsnappyhost.so"

"$jdk/bin/javac" --release 11 -classpath "$sdk:$jar" -d "$out/classes" \
  "$here/Runner.java" "$here/Payload.java"
for class in SnappyNative SnappyApi SnappyErrorCode; do
  (cd "$out/classes" && "$jdk/bin/jar" xf "$jar" "org/xerial/snappy/$class.class")
done
"$jdk/bin/jar" cf "$out/probe.jar" -C "$out/classes" .
"$tools/d8" --min-api 29 --lib "$sdk" --output "$out/dex" "$out/probe.jar"
"$tools/aapt2" link -I "$sdk" --manifest "$here/AndroidManifest.xml" -o "$out/base.apk"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
import zipfile
root = Path(sys.argv[1])
with zipfile.ZipFile(root / "base.apk", "a", zipfile.ZIP_DEFLATED) as apk:
    apk.write(root / "dex/classes.dex", "classes.dex")
    for lib in sorted((root / "lib/arm64-v8a").glob("*.so")):
        apk.write(lib, lib.relative_to(root))
PY
"$tools/zipalign" -f -p 4 "$out/base.apk" "$out/aligned.apk"
key=${SNAPPY_TEST_KEYSTORE:-${ANDROID_USER_HOME:-$HOME/.android}/debug.keystore}
if [[ ! -f $key ]]; then
  key="$out/test.jks"
  if [[ ! -f $key ]]; then
    "$jdk/bin/keytool" -genkeypair -keystore "$key" -alias test -storepass android \
      -keypass android -keyalg RSA -validity 365 -dname 'CN=Local Snappy ART test'
  fi
fi
"$tools/apksigner" sign --ks "$key" --ks-pass pass:android --out "$out/probe.apk" "$out/aligned.apk"
"$tools/apksigner" verify "$out/probe.apk"
(cd "$out" && sha256sum probe.apk lib/arm64-v8a/*.so) >"$out/sha256.txt"
