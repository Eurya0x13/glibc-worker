#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
base="$here/../carrier-lifecycle"
core=$(cd "$here/../../.." && pwd)
variant=${1:?usage: build.sh CARRIER_LIBC_VARIANT OUTPUT}
out=${2:?}
cc=aarch64-linux-gnu-gcc
flags=(-O2 -g -ffixed-x18 -Wall -Wextra -Werror)
extra=()
if [[ -f $variant/probe-profile.h ]] && grep -qx '#define CARRIER_LIBC 1' "$variant/probe-profile.h"; then
  flags+=(-DGW_CHECK_C_LOCALE)
  extra=("$here/../locale/probe.c")
fi
if grep -qsx '#define CARRIER_COMPAT 1' "$variant/probe-profile.h"; then
  flags+=(-DGW_EXPANDED_LOCALE=1 -DGW_EXPANDED_LOCKS)
fi

# Keep the same GNU owner, lifetime gate, version reuse and live-close test.
# The replacement module inserts mutex checks inside each genuine DSO frame.
"$base/build.sh" "$variant" "$out"
python3 "$core/scripts/build-bootstrap-plan.py" "$out/bootstrap-plan-gnu" --target aarch64-linux-gnu
"$cc" "${flags[@]}" -std=gnu17 -I"$core/src/bootstrap" -I"$core/include" \
  "$base/host.c" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/bootstrap-plan-gnu/bootstrap_plan.o" \
  -pthread -o "$out/host-gnu"
"$cc" "${flags[@]}" -fPIC -c "$here/module.c" -o "$out/mutex.o"
for version in first second; do
  byte=37
  if [[ $version == second ]]; then byte=79; fi
  "$cc" "${flags[@]}" -fPIC -mtls-dialect=desc -DINITIAL_BYTE="$byte" -Dvisit=tls_visit \
    -c "$base/tls.c" -o "$out/$version.o"
  "$cc" "${flags[@]}" -fPIC -shared -Wl,-z,now "$out/$version.o" "$out/mutex.o" \
    "${extra[@]}" "$out/gd.o" "$out/ld.o" \
    -pthread -o "$out/$version.so"

  elf="$out/elf-evidence"
  aarch64-linux-gnu-readelf -rW "$out/$version.so" >"$elf/$version.relocations"
  for name in lock trylock unlock; do
    grep -Eq "R_AARCH64_JUMP_SLOT .* pthread_mutex_$name@GLIBC_" "$elf/$version.relocations"
  done
  for rel in TLSDESC TLS_DTPMOD64 TLS_DTPREL64; do
    grep -Eq "R_AARCH64_$rel .* trial_bank " "$elf/$version.relocations"
  done
  grep -Eq 'R_AARCH64_TLS_DTPMOD64[[:space:]]+0$' "$elf/$version.relocations"
  grep -Eq 'R_AARCH64_JUMP_SLOT .* __tls_get_addr@' "$elf/$version.relocations"
  for form in desc gd ld; do
    code="$elf/$version.$form.disassembly"
    aarch64-linux-gnu-objdump -d --disassemble="via_$form" "$out/$version.so" >"$code"
    if [[ $form == desc ]]; then
      grep -Eq '[[:space:]]blr[[:space:]]+x[0-9]+' "$code"
      grep -Eq '[[:space:]]mrs[[:space:]].*tpidr_el0' "$code"
    else
      grep -Eq '[[:space:]]bl[[:space:]].*<__tls_get_addr@plt>' "$code"
    fi
  done
done
