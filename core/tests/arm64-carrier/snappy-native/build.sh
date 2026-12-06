#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
base="$here/../carrier-lifecycle"
core=$(cd "$here/../../.." && pwd)
v=$(realpath "${1:?usage: build.sh CARRIER_VARIANT SNAPPY_JAR OUT}")
jar=$(realpath "${2:?}")
out=${3:?}
jdk=${JAVA_HOME:-$(dirname "$(dirname "$(realpath "$(command -v javac)")")")}
cc=aarch64-linux-gnu-gcc
flags=(-O2 -g -ffixed-x18 -Wall -Wextra -Werror)
locale=()
if grep -qx '#define CARRIER_LIBC 1' "$v/probe-profile.h"; then
  flags+=(-DGW_CHECK_C_LOCALE)
  locale=("$here/../locale/probe.c")
fi

mkdir -p "$out/desktop"
[[ $(sha256sum "$jar" | cut -d' ' -f1) == 1c03ce77b3f2e926c25a952612e372404d80bc88c6c8052bede964804fabd732 ]]
unzip -p "$jar" org/xerial/snappy/native/Linux/aarch64/libsnappyjava.so >"$out/libtrial_snappy.so"
[[ $(sha256sum "$out/libtrial_snappy.so" | cut -d' ' -f1) == d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54 ]]
unzip -p "$jar" org/xerial/snappy/native/Linux/x86_64/libsnappyjava.so >"$out/desktop/libsnappyjava.so"
[[ $(sha256sum "$out/desktop/libsnappyjava.so" | cut -d' ' -f1) == 1b6b9db29b2603be5bb69bf76af473731499a92db3defab605ef98d4656583e4 ]]
cc -O2 -fPIC -shared -Wall -Wextra -Werror -I"$jdk/include" -I"$jdk/include/linux" \
  "$here/address.c" -o "$out/desktop/libaddress.so"
"$jdk/bin/javac" -classpath "$jar" -d "$out/desktop" "$here/DesktopOracle.java"
"$jdk/bin/java" -Xcheck:jni -classpath "$out/desktop:$jar" DesktopOracle "$(realpath "$out/desktop")"

"$base/build.sh" "$v" "$out"
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan-gnu" --target aarch64-linux-gnu
"$cc" "${flags[@]}" -I"$core/src/bootstrap" -I"$core/include" "$base/host.c" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan-gnu/bootstrap_plan.o" -pthread -o "$out/host-gnu"
aarch64-linux-gnu-strip --strip-debug "$v/libm.so.6" -o "$out/libm.so.6"
"$cc" "${flags[@]}" -I"$jdk/include" -I"$jdk/include/linux" -fPIC -c "$here/consumer.c" -o "$out/snappy.o"
for version in first second; do
  byte=37
  if [[ $version == second ]]; then byte=79; fi
  "$cc" "${flags[@]}" -fPIC -mtls-dialect=desc -DINITIAL_BYTE="$byte" -Dvisit=tls_visit \
    -c "$base/tls.c" -o "$out/$version.o"
  "$cc" "${flags[@]}" -fPIC -shared -Wl,-z,now "$out/$version.o" "$out/snappy.o" \
    "${locale[@]}" "$out/gd.o" "$out/ld.o" -L"$out" -l:libtrial_snappy.so -ldl -o "$out/$version.so"
  aarch64-linux-gnu-readelf -dW "$out/$version.so" >"$out/$version.dynamic"
  grep -q '(NEEDED).*\[libtrial_snappy.so\]' "$out/$version.dynamic"
done
aarch64-linux-gnu-objdump -dW "$out/libtrial_snappy.so" >"$out/snappy-disassembly.txt"
