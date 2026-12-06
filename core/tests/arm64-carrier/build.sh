#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../.." && pwd)
out=${1:?usage: build.sh VARIANT_BUILD LZ4_JAR_OR_SO SNAPPY_JAR_OR_SO}
out=$(realpath "$out")
input=$(realpath "${2:?supply the original lz4-java 1.8.0 JAR or extracted .so}")
snappy=$(realpath "${3:?supply the original snappy-java 1.1.10.12 JAR or extracted .so}")
manifest="$here/AndroidManifest.xml"
apk="$out/app"
case ${4:-} in
  "") ;;
  --art-events) apk="$out/app-events" ;;
  *)
    echo "Expected optional --art-events" >&2
    exit 2
    ;;
esac
stage="$apk/lib/arm64-v8a"
tools="${ANDROID_HOME:?}/build-tools/36.0.0"
sdk="$ANDROID_HOME/platforms/android-36/android.jar"
# Variant builds from the initial (baseline-only) experiment have no profile header.
profile=(-DCARRIERS_ONLY=0)
if [[ -f $out/probe-profile.h ]]; then profile=(-include "$out/probe-profile.h"); fi
cc="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
export PATH="${JAVA_HOME:?}/bin:$PATH"
mkdir -p "$stage" "$apk"/{classes,dex}

verify_module() {
  python3 - "$core/../jvm-jni/tests/config/native-jars.json" "$2" "$stage/libtrial_$1.so" "$1" <<'PY'
import hashlib, json, sys, zipfile
from pathlib import Path
entries = json.loads(Path(sys.argv[1]).read_text())
entry = next(x for x in entries if x["id"] == sys.argv[4])
target = entry["targets"]["arm64-v8a"]
p = Path(sys.argv[2])
if zipfile.is_zipfile(p):
    if hashlib.sha256(p.read_bytes()).hexdigest() != entry["jar_sha256"]:
        sys.exit("JAR checksum mismatch")
    with zipfile.ZipFile(p) as z:
        data = z.read(target["resource"])
else:
    data = p.read_bytes()
if hashlib.sha256(data).hexdigest() != target["sha256"]:
    sys.exit("original GNU DSO checksum mismatch")
Path(sys.argv[3]).write_bytes(data)
PY
}
verify_module lz4 "$input"
verify_module snappy "$snappy"
aarch64-linux-gnu-gcc -O2 -ffixed-x18 -shared -fPIC "$here/ie-control.c" -o "$stage/libtrial_ie.so"
symbol_size=$(aarch64-linux-gnu-readelf --dyn-syms --wide "$stage/libtrial_lz4.so" | awk '$8=="XXH64" {print $3}')
[[ "$symbol_size" =~ ^[1-9][0-9]*$ ]]
aarch64-linux-gnu-strip --strip-debug "$out/libm.so.6" -o "$stage/libtrial_m.so"
aarch64-linux-gnu-strip --strip-debug "$out/obj/libc.so" -o "$stage/libtrial_libc.so"
aarch64-linux-gnu-strip --strip-debug "$out/obj/elf/ld.so" -o "$stage/libtrial_loader.so"
# A new provider combination can be exercised only as an explicitly
# identified candidate of this isolated test. Preserve its decision record.
router="$here/admission/route.py"
python3 "$router" --probe-build --stage "$stage" "$stage/libtrial_lz4.so" \
  XXH64 Java_net_jpountz_xxhash_XXHashJNI_XXH64BB >"$apk/lz4-route.json"
python3 "$router" --probe-build --stage "$stage" "$stage/libtrial_snappy.so" \
  __cxa_get_globals_fast >"$apk/snappy-route.json"
aarch64-linux-gnu-gcc -std=gnu17 -O2 -Wall -Wextra -Werror -ffixed-x18 -fPIE -pie \
  -Wl,-z,now "$here/guest.c" "$here/art-events/window.S" -ldl -pthread -o "$stage/libtrial_service.so"
event_sources=()
event_java=()
if [[ ${4:-} == --art-events ]]; then
  manifest="$apk/AndroidManifest.xml"
  sed -e 's/<application /<application android:debuggable="true" /' \
    -e '/<\/manifest>/i\  <instrumentation android:name=".EventInstrumentation" android:targetPackage="dev.glibcworker.hosttp" />' \
    "$here/AndroidManifest.xml" >"$manifest"
  event_java=("$here/art-events/EventInstrumentation.java")
  mkdir -p "$apk/jvmti"
  # Use the portable JVMTI header only. The NDK supplies jni.h.
  cp "$JAVA_HOME/include/jvmti.h" "$apk/jvmti/"
  "$cc" -O2 -Wall -Wextra -Werror -fPIC -shared "$here/art-events/agent.c" \
    -o "$stage/libeventagent.so"
  event_sources=(-I"$apk/jvmti" "$here/art-events/events.c")
fi
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan" \
  --target aarch64-linux-android.29
"$cc" -std=gnu17 -O2 -fPIC -shared -Wall -Wextra -Werror -DHASH_SYMBOL_SIZE="$symbol_size" "${profile[@]}" \
  -I"$core/src/bootstrap" -I"$core/include" "$here/host.c" "${event_sources[@]}" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan/bootstrap_plan.o" \
  -llog -ldl -o "$stage/libhostprobe.so"

javac --release 8 -cp "$sdk" -d "$apk/classes" "$here/Probe.java" "$here/art-events/ArtEvents.java" "${event_java[@]}"
jar cf "$apk/probe.jar" -C "$apk/classes" .
"$tools/d8" --min-api 29 --lib "$sdk" --output "$apk/dex" "$apk/probe.jar"
"$tools/aapt2" link -I "$sdk" --manifest "$manifest" -o "$apk/base.apk"
python3 - "$apk" <<'PY'
from pathlib import Path
import sys, zipfile
root = Path(sys.argv[1])
with zipfile.ZipFile(root / "base.apk", "a", zipfile.ZIP_DEFLATED) as z:
    z.write(root / "dex/classes.dex", "classes.dex")
    for path in sorted((root / "lib/arm64-v8a").glob("*.so")):
        z.write(path, path.relative_to(root))
PY
"$tools/zipalign" -f -p 4 "$apk/base.apk" "$apk/aligned.apk"
if [[ ! -f "$apk/test.jks" ]]; then
  keytool -genkeypair -alias probe -keystore "$apk/test.jks" -storepass android \
    -keypass android -keyalg RSA -validity 365 -dname 'CN=Local ARM64 test'
fi
"$tools/apksigner" sign --ks "$apk/test.jks" --ks-pass pass:android --out "$apk/probe.apk" "$apk/aligned.apk"
