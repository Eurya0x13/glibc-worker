#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
base="$here/../carrier-lifecycle"
core=$(cd "$here/../../.." && pwd)
v=$(realpath "${1:?usage: build.sh VARIANT DH_LZ4_ELF OUTPUT}")
mod=$(realpath "${2:?}")
out=${3:?}
sha=25f2e16f54b0232d281fc882ba88c3fb6a4d4ae80c9df35d3c3e19457be8b7cc
[[ $(sha256sum "$mod" | cut -d' ' -f1) == "$sha" ]]
elf="$out/elf-evidence"
mkdir -p "$elf"
for name in XXH64 XXH64_createState XXH64_reset XXH64_update XXH64_digest XXH64_freeState; do
  code="$elf/$name.disassembly"
  aarch64-linux-gnu-objdump -d --disassemble="$name" "$mod" >"$code"
  grep -q " <$name>:" "$code"
  # Android reserves x18. Check the fixed machine code of each new entry.
  if grep -Eq '\b[wx]18\b|\btpidr_el0\b' "$code"; then
    echo "Unexpected platform register in $name" >&2
    exit 1
  fi
done
grep -q '<malloc@plt>' "$elf/XXH64_createState.disassembly"
grep -q '<free@plt>' "$elf/XXH64_freeState.disassembly"

cc=aarch64-linux-gnu-gcc
ndk="${ANDROID_NDK_HOME:?}/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
flags=(-std=gnu17 -O2 -g -Wall -Wextra -Werror -ffixed-x18)
locale=()
if grep -qx '#define CARRIER_LIBC 1' "$v/probe-profile.h"; then
  flags+=(-DGW_CHECK_C_LOCALE)
  locale=("$here/../locale/probe.c")
fi
if grep -qsx '#define CARRIER_COMPAT 1' "$v/probe-profile.h"; then
  flags+=(-DGW_EXPANDED_LOCALE=1)
fi

"$base/build.sh" "$v" "$out/base"
python3 "$core/scripts/build-bootstrap-plan.py" "$out/base/bootstrap-plan-gnu" \
  --target aarch64-linux-gnu
"$cc" "${flags[@]}" -I"$core/src/bootstrap" -I"$core/include" "$base/host.c" \
  "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
  "$out/base/bootstrap-plan-gnu/bootstrap_plan.o" -pthread -o "$out/base/host-gnu"

for mode in control carrier; do
  dest="$out/$mode"
  mkdir -p "$dest"
  cp -a "$out/base/pads" "$dest/"
  for file in host host-gnu owner ld-linux-aarch64.so.1 libc.so.6; do
    cp "$out/base/$file" "$dest/"
  done
  cp "$mod" "$dest/libtrial_stream.so"
  stream=0
  if [[ $mode == carrier ]]; then stream=1; fi
  if grep -qx '#define CARRIER_ALLOCATOR 1' "$v/probe-profile.h"; then
    heap=(-DGW_CHECK_STREAM_HEAP -DSTREAMING="$stream")
    for compiler in "$cc" "$ndk"; do
      host=host
      plan="$out/base/bootstrap-plan/bootstrap_plan.o"
      if [[ $compiler == "$cc" ]]; then
        host=host-gnu
        plan="$out/base/bootstrap-plan-gnu/bootstrap_plan.o"
      fi
      "$compiler" "${flags[@]}" "${heap[@]}" -I"$core/src/bootstrap" -I"$core/include" \
        "$base/host.c" "$core/src/bootstrap/loader_image.c" "$core/src/bootstrap/clone.S" \
        "$plan" -pthread -o "$dest/$host"
    done
    "$cc" "${flags[@]}" "${heap[@]}" -fPIE -pie -Wl,-z,now "$base/owner.c" -ldl -o "$dest/owner"
  fi
  "$cc" "${flags[@]}" -fPIC -DSTREAMING="$stream" -c "$here/module.c" -o "$dest/stream.o"
  for version in first second; do
    byte=37
    if [[ $version == second ]]; then byte=79; fi
    "$cc" "${flags[@]}" -fPIC -mtls-dialect=desc -DINITIAL_BYTE="$byte" -Dvisit=tls_visit \
      -c "$base/tls.c" -o "$dest/$version.o"
    "$cc" "${flags[@]}" -fPIC -shared -Wl,-z,now "$dest/$version.o" "$dest/stream.o" \
      "${locale[@]}" "$out/base/gd.o" "$out/base/ld.o" -L"$dest" -l:libtrial_stream.so \
      -o "$dest/$version.so"
    aarch64-linux-gnu-readelf -dW "$dest/$version.so" >"$dest/$version.dynamic"
    grep -q '(NEEDED).*\[libtrial_stream.so\]' "$dest/$version.dynamic"
  done
done
