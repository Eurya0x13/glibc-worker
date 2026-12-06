#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
variant=$(realpath "${1:?usage: build.sh ADVANCED_VARIANT OUTPUT [gnu]}")
out=${2:?}
mkdir -p "$out"
cc=aarch64-linux-gnu-gcc
cxx=aarch64-linux-gnu-g++
if [[ ${3:-android} == gnu ]]; then
  hostcc=$cc
  host_target=aarch64-linux-gnu
else
  hostcc="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
  host_target=aarch64-linux-android.29
fi
opts=(-O2 -g -ffixed-x18 -Wall -Wextra -Werror)
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan" --target "$host_target"
"$hostcc" -std=gnu17 "${opts[@]}" "$here/host.c" -I"$core/src/bootstrap" -I"$core/include" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan/bootstrap_plan.o" -pthread -o "$out/host"
"$cc" -std=gnu17 "${opts[@]}" "$here/owner.c" -Wl,-z,now -ldl -pthread -o "$out/owner"
objects=()
exceptions=(-fno-exceptions -fno-rtti)
if grep -qx '#define CARRIER_COMPAT 1' "$variant/probe-profile.h"; then
  exceptions=(-DGW_CARRIER_COMPAT)
  "$cc" -std=gnu17 "${opts[@]}" -fPIC -c "$here/../gnu-compat/workload.c" -o "$out/compat.o"
  objects=("$out/compat.o")
  locale_data=${GW_C_UTF8_LOCALE:-/usr/lib/locale/C.utf8}
  mkdir -p "$out/locale"
  cp -a "$locale_data/." "$out/locale/C.utf8"
fi
"$cxx" -std=gnu++17 "${opts[@]}" "${exceptions[@]}" -fno-gnu-unique -fPIC -shared \
  "$here/module.cc" "${objects[@]}" -Wl,-z,now -o "$out/dtors.so"
for name in libstdc++.so.6 libgcc_s.so.1; do
  cp -L "$("$cxx" -print-file-name="$name")" "$out/$name"
done
aarch64-linux-gnu-strip --strip-debug "$variant/libm.so.6" -o "$out/libm.so.6"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/elf/ld.so" -o "$out/ld-linux-aarch64.so.1"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/libc.so" -o "$out/libc.so.6"
