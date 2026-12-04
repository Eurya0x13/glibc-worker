#!/usr/bin/env bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
jar=$(realpath "${1:?usage: run.sh SNAPPY_1.1.10.12_JAR OUTPUT}")
out=$(realpath -m "${2:?}")
jdk=${JAVA_HOME:-$(dirname "$(dirname "$(realpath "$(command -v javac)")")")}
cc=${AARCH64_CC:-aarch64-linux-gnu-gcc}
qemu=${QEMU_AARCH64:-qemu-aarch64}
sysroot=${QEMU_LD_PREFIX:-/usr/aarch64-linux-gnu}
mkdir -p "$out"

[[ $(sha256sum "$jar" | cut -d' ' -f1) == 1c03ce77b3f2e926c25a952612e372404d80bc88c6c8052bede964804fabd732 ]]
unzip -p "$jar" org/xerial/snappy/native/Linux/aarch64/libsnappyjava.so >"$out/libsnappyjava.so"
[[ $(sha256sum "$out/libsnappyjava.so" | cut -d' ' -f1) == d2540392eb2d856e425685a0314d0a6d641379ecd74d7d7f1475391d90fb1e54 ]]

"$cc" -std=gnu17 -O2 -ffixed-x18 -fno-builtin-malloc -fno-builtin-free \
  -Wall -Wextra -Werror -I"$jdk/include" -I"$jdk/include/linux" "$here/probe.c" \
  -Wl,--export-dynamic -ldl -o "$out/probe"
"$qemu" -L "$sysroot" "$out/probe" "$out/libsnappyjava.so" | tee "$out/result.log"
