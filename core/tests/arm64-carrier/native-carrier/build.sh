#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
variant=$(realpath "${1:?usage: build.sh VARIANT OUT}")
out=${2:?}
mkdir -p "$out"
cc=aarch64-linux-gnu-gcc
cc_host="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
common=(-std=gnu17 -O2 -Wall -Wextra -Werror -ffixed-x18)
for module in early late; do
  source=module
  if [[ $module == late ]]; then source=late; fi
  "$cc" "${common[@]}" -fPIC -shared -Wl,-z,now "$here/$source.c" -o "$out/$module.so"
done

desc=$(aarch64-linux-gnu-readelf -rW "$out/late.so" | awk '$3=="R_AARCH64_TLSDESC" {print $1}')
dynamic=$(aarch64-linux-gnu-nm "$variant/obj/elf/ld.so" | awk '$3=="_dl_tlsdesc_dynamic" {print $1}')
[[ $desc =~ ^[[:xdigit:]]+$ && $dynamic =~ ^[[:xdigit:]]+$ ]]
"$cc" "${common[@]}" -fPIE -pie -Wl,-z,now -DLATE_DESC_RVA=0x"$desc" \
  -DDYNAMIC_RVA=0x"$dynamic" "$here/owner.c" -ldl -pthread -o "$out/owner"
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan" \
  --target aarch64-linux-android.29
"$cc_host" "${common[@]}" -I"$core/src/bootstrap" -I"$core/include" \
  "$here/host.c" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan/bootstrap_plan.o" -o "$out/host"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/elf/ld.so" -o "$out/ld-linux-aarch64.so.1"
aarch64-linux-gnu-strip --strip-debug "$variant/obj/libc.so" -o "$out/libc.so.6"
