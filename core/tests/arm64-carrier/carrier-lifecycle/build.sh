#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
core=$(cd "$here/../../.." && pwd)
v=$(realpath "${1:?usage: build.sh VARIANT OUT}")
out=${2:?}
cc=aarch64-linux-gnu-gcc
ndk="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
flags=(-O2 -Wall -Wextra -Werror -ffixed-x18)
locale_source=()
if [[ -f $v/probe-profile.h ]] && grep -qx '#define CARRIER_LIBC 1' "$v/probe-profile.h"; then
  flags+=(-DGW_CHECK_C_LOCALE)
  locale_source=("$here/../locale/probe.c")
fi
if grep -qsx '#define CARRIER_COMPAT 1' "$v/probe-profile.h"; then
  flags+=(-DGW_EXPANDED_LOCALE=1)
fi
elf="$out/elf-evidence"
mkdir -p "$elf" "$out/pads"

require_match() {
  if ! grep -Eq "$2" "$1"; then
    printf 'Expected %s in %s\n' "$2" "$1" >&2
    exit 1
  fi
}

# Each copy has a distinct inode and no SONAME. GNU ld.so must create a
# different link_map and TLS module ID for every loaded pad.
pad_count=$(awk '$1 == "#define" && $2 == "GW_TRIAL_PAD_MODULES" {print $3}' "$here/protocol.h")
[[ $pad_count =~ ^[1-9][0-9]*$ ]]
printf '%s\n' '__thread unsigned char gw_pad;' \
  | "$cc" "${flags[@]}" -fPIC -shared -nostdlib -x c - -o "$out/pad.so"
aarch64-linux-gnu-readelf -lW "$out/pad.so" >"$elf/pad.headers"
require_match "$elf/pad.headers" '^[[:space:]]*TLS[[:space:]]'
for ((i = 0; i < pad_count; i++)); do
  cp "$out/pad.so" "$out/pads/pad-$i.so"
done

"$cc" "${flags[@]}" -fPIC -mtls-dialect=trad -c "$here/gd.c" -o "$out/gd.o"
"$cc" -fPIC -c "$here/ld.S" -o "$out/ld.o"
aarch64-linux-gnu-readelf -rW "$out/gd.o" >"$elf/gd.relocations"
aarch64-linux-gnu-readelf -rW "$out/ld.o" >"$elf/ld.relocations"
for rel in ADR_PAGE21 ADD_LO12_NC; do
  require_match "$elf/gd.relocations" "R_AARCH64_TLSGD_$rel .* trial_bank "
  require_match "$elf/ld.relocations" "R_AARCH64_TLSLD_$rel .* local_bank "
done
for rel in ADD_DTPREL_HI12 ADD_DTPREL_LO12_NC; do
  require_match "$elf/ld.relocations" "R_AARCH64_TLSLD_$rel .* local_bank "
done

for version in first second; do
  byte=37
  if [[ $version == second ]]; then byte=79; fi
  "$cc" "${flags[@]}" -fPIC -mtls-dialect=desc -DINITIAL_BYTE="$byte" -shared -Wl,-z,now \
    "$here/tls.c" "${locale_source[@]}" "$out/gd.o" "$out/ld.o" -o "$out/$version.so"

  relocs="$elf/$version.relocations"
  aarch64-linux-gnu-readelf -rW "$out/$version.so" >"$relocs"
  for rel in TLSDESC TLS_DTPMOD64 TLS_DTPREL64; do
    require_match "$relocs" "R_AARCH64_$rel .* trial_bank "
  done
  require_match "$relocs" 'R_AARCH64_TLS_DTPMOD64[[:space:]]+0$'
  require_match "$relocs" 'R_AARCH64_JUMP_SLOT .* __tls_get_addr@'

  for form in desc gd ld; do
    code="$elf/$version.$form.disassembly"
    aarch64-linux-gnu-objdump -d --disassemble="via_$form" "$out/$version.so" >"$code"
    if [[ $form == desc ]]; then
      require_match "$code" '[[:space:]]blr[[:space:]]+x[0-9]+'
      require_match "$code" '[[:space:]]mrs[[:space:]].*tpidr_el0'
    else
      require_match "$code" '[[:space:]]bl[[:space:]].*<__tls_get_addr@plt>'
    fi
  done
  printf 'Verified final %s.so TLS descriptor, global-dynamic and local-dynamic code and relocations\n' "$version"
done
"$cc" "${flags[@]}" -fPIE -pie -Wl,-z,now "$here/owner.c" -ldl -o "$out/owner"
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan" \
  --target aarch64-linux-android.29
"$ndk" "${flags[@]}" -I"$core/src/bootstrap" -I"$core/include" "$here/host.c" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan/bootstrap_plan.o" -o "$out/host"
aarch64-linux-gnu-strip --strip-debug "$v/obj/elf/ld.so" -o "$out/ld-linux-aarch64.so.1"
aarch64-linux-gnu-strip --strip-debug "$v/obj/libc.so" -o "$out/libc.so.6"
