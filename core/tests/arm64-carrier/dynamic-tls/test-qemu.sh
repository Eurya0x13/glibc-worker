#!/usr/bin/env bash
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
obj=$(realpath "${1:?usage: test-qemu.sh patched-glibc-obj-dir}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cc=aarch64-linux-gnu-gcc
flags=(-O2 -g -ffixed-x18 -Wall -Wextra -Werror)

"$cc" "${flags[@]}" -fPIC -mtls-dialect=desc -c "$src/qemu-module.c" -o desc.o
"$cc" "${flags[@]}" -fPIC -mtls-dialect=trad -DTRADITIONAL -c "$src/qemu-module.c" -o trad.o
"$cc" -shared desc.o trad.o -o module-0.so
for i in {1..23}; do cp module-0.so "module-$i.so"; done
aarch64-linux-gnu-readelf -rW module-0.so | rg 'TLSDESC|DTPMOD|DTPREL|__tls_get_addr'

"$cc" "${flags[@]}" -fno-stack-protector "$src/qemu-owner.c" "$src/qemu-tp.S" -ldl -o owner
runner=(qemu-aarch64 "$obj/elf/ld.so" --library-path "$obj" ./owner)
"${runner[@]}"
for mode in desc trad; do
  status=0
  "${runner[@]}" "$mode" >fail.log 2>&1 || status=$?
  [[ $status == 127 ]]
  rg -F 'shadow TLS: unprepared carrier access' fail.log
done
