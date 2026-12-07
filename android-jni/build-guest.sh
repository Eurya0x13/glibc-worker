#!/usr/bin/env bash
# GNU-side JNI service. All dependency locations are supplied by the owner.
set -euo pipefail
project_root=$(cd "$(dirname "$0")" && pwd)
: "${GW_GUEST_CC:?Set the GNU compiler}"
: "${GW_GUEST_OUT:?Set the GNU service output file}"
: "${GW_CORE_INCLUDE:?Set installed core include directory}"
: "${GW_DLOPEN_INCLUDE:?Set installed loader include directory}"
: "${GW_JNI_INCLUDE:?Set VM-neutral JNI header directory}"
: "${GW_FFI_GUEST:?Set GNU libffi prefix}"
: "${GW_JNI_GENERATED:?Set JNI generated directory}"
mkdir -p "$(dirname "$GW_GUEST_OUT")"
flags=(-O3 -g -fPIC -Wall -Wextra -Werror -DGW_DOMAIN_JNI)
case "${GW_ABI:?Set the target ABI}" in
  arm64-v8a) zig_target=aarch64-linux-gnu ;;
  x86_64) zig_target=x86_64-linux-gnu ;;
  *)
    echo "Unsupported Guest Zig target: $GW_ABI" >&2
    exit 2
    ;;
esac
zig_out=$(dirname "$GW_GUEST_OUT")/generated/guest-zig
"${ZIG:-zig}" build --build-file "$project_root/build.zig" guest-handoff \
  --prefix "$zig_out" --cache-dir "$zig_out/cache" \
  --global-cache-dir "$project_root/build/zig-global-cache" \
  -Dtarget="$zig_target" -Dcpu=baseline
dispatch=${GW_GUEST_DISPATCH:-}
guest_libraries=()
if [[ ${GW_NATIVE_UNWIND_INTEGRATION:-0} == 1 ]]; then
  : "${GW_CORE_SIGNAL_QUEUE:?Set the installed Core signal queue object}"
  if [[ -n $dispatch ]]; then
    echo "Borrowed JNI does not use the TP-switching unwind transport" >&2
    exit 2
  fi
  flags+=(-DGW_DOMAIN_NONLOCAL -D_GNU_SOURCE= -fexceptions
    -include "$GW_CORE_INCLUDE/internal/guest-kernel-syscall.h")
  unwind_sources=("$project_root/src/guest/domain_jump.c")
  unwind_sources+=(
    "$project_root/src/guest/domain_signal_workers.c"
    "$GW_CORE_INCLUDE/internal/guest-signal-io.c"
    "$GW_CORE_INCLUDE/internal/guest-signal-dispatch.c"
    "$GW_CORE_INCLUDE/internal/guest-descriptor-syscall.c"
    "$GW_CORE_INCLUDE/internal/signal-actions.c"
    "$GW_CORE_INCLUDE/internal/signal-consuming.c"
    "$GW_CORE_INCLUDE/internal/guest-signalfd.c"
    "$GW_CORE_INCLUDE/internal/guest-ready.c"
    "$GW_CORE_INCLUDE/internal/guest-epoll.c"
    "$GW_CORE_INCLUDE/internal/guest-fd-lease.c"
    "$GW_CORE_INCLUDE/internal/signal-execution.c"
    "$GW_CORE_INCLUDE/internal/signal-execution-guest.c"
    "$GW_CORE_INCLUDE/internal/start.S"
    "$GW_CORE_INCLUDE/internal/signal-targets.c"
    "$GW_CORE_SIGNAL_QUEUE"
    "$GW_CORE_INCLUDE/internal/signal-user-copy.c"
  )
else
  unwind_sources=()
fi
if [[ -n ${GW_ABI_FLAGS_FILE:-} ]]; then
  mapfile -t abi_flags <"$GW_ABI_FLAGS_FILE"
  flags+=("${abi_flags[@]}")
fi
includes=(-I"$project_root/include"
  -I"$project_root/src/common" -I"$project_root/src/guest"
  -I"$GW_CORE_INCLUDE" -I"$GW_CORE_INCLUDE/internal" -I"$GW_DLOPEN_INCLUDE" -I"$GW_JNI_INCLUDE"
  -I"$(dirname "$GW_JNI_GENERATED")" -I"$GW_FFI_GUEST/include")
target="$GW_GUEST_OUT"
if [[ -n $dispatch ]]; then
  : "${GW_CORE_GNU_OWNER_LIB:?Set the installed Core GNU owner archive}"
  flags+=(-DGW_JNI_BORROWED_SERVICE -shared '-Wl,-z,defs,-z,now'
    '-Wl,-soname,libguest_dispatch.so')
  if [[ ${GW_ABI:?Set the target ABI} == arm64-v8a ]]; then
    flags+=(-ffixed-x18)
  fi
  guest_libraries+=("$GW_CORE_GNU_OWNER_LIB")
  target="$dispatch"
fi

"$GW_GUEST_CC" "${flags[@]}" "${includes[@]}" \
  "$project_root/src/guest/domain_service.c" "$project_root/src/guest/full_guest.c" \
  "$project_root/src/guest/rpc.c" "$project_root/src/guest/guest_loader.c" \
  "$GW_FFI_GUEST/lib/libffi.a" \
  "$zig_out/guest_handoff.o" "${unwind_sources[@]}" \
  "$GW_CORE_INCLUDE/internal/signal-stack.S" "${guest_libraries[@]}" \
  -ldl -pthread -o "$target"

if [[ -n $dispatch ]]; then
  "$GW_GUEST_CC" -O2 -Wall -Wextra -Werror "${includes[@]}" -fPIE -pie \
    "$project_root/src/guest/borrowed-launch.c" "$dispatch" -o "$GW_GUEST_OUT"
fi
