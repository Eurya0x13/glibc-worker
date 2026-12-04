#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 3 ]]; then
  printf 'Usage: %s JDK_DIRECTORY GNU_RUNTIME_DIRECTORY OUTPUT_DIRECTORY\n' "$0" >&2
  exit 2
fi

fixture=$(realpath "$(dirname "$0")")
core=$(realpath "$fixture/../..")
host_jni="$core/../android-jni/src/host"
jdk=$(realpath "$1")
runtime=$(realpath "$2")
mkdir -p "$3"
out=$(realpath "$3")
loader=ld-linux-x86-64.so.2
recovery="$fixture/recovery"

"$jdk/bin/javac" --release 11 -d "$out" "$recovery/RecoveryWindow.java"
"${CC:-cc}" -std=gnu17 -O2 -Wall -Wextra -Werror -pthread \
  -I"$jdk/include" -I"$jdk/include/linux" -I"$core/include" -I"$core/src/runtime" -I"$core/src/domain" \
  -I"$fixture" -I"$host_jni" "$host_jni/recovery-resources.c" \
  "$core/src/domain/borrowed-recovery.c" "$recovery/owner-recovery.c" "$recovery/managed-recovery.c" \
  "$recovery/managed-recovery-desktop.c" -ldl -o "$out/recover"
install -m 700 "$runtime/$loader" "$out/$loader"
for fortify in 2 0; do
  module="$out/librecovery-module-fortify-$fortify.so"
  "${CC:-cc}" -std=gnu17 -O2 -Wall -Wextra -Werror \
    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE="$fortify" -fPIC -shared \
    -I"$jdk/include" -I"$jdk/include/linux" "$recovery/recovery-module.c" \
    -Wl,-z,defs,-z,now -o "$module"

  for mode in tiered interpreted; do
    options=()
    if [[ $mode == interpreted ]]; then
      options+=(--interpreted)
    fi
    printf 'fortify=%s ' "$fortify"
    "$out/$loader" --library-path "$out:$runtime:$jdk/lib/server:$jdk/lib" \
      "$out/recover" "$jdk/lib/server/libjvm.so" "$out" "$module" "${options[@]}"
  done
done
