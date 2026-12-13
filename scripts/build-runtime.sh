#!/usr/bin/env bash
# Compose project builds; project-specific staging lives with each project.
set -euo pipefail
cd "$(dirname "$0")/.."
target_env=$(python3 scripts/target.py --shell)
eval "$target_env"
ndk=$(python3 scripts/target.py --ndk)
ccndk="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/${GW_NDK_TRIPLET}29-clang"
contexts=${GW_CONTEXTS:-16}
binding_backend=${GW_BINDING_BACKEND:-zig}
[[ $binding_backend == zig ]] || {
  echo 'The C resource backend was removed; GW_BINDING_BACKEND must be zig' >&2
  exit 2
}

[[ $contexts =~ ^[1-9][0-9]*$ && $contexts -ge 2 && $contexts -le 256 ]] || {
  echo 'GW_CONTEXTS must be between 2 and 256' >&2
  exit 2
}

rpc_profile=${GW_RPC_PROFILE:-0}
rpc_spin_ns=${GW_RPC_SPIN_NS:-20000}
wake_filter=${GW_FUTEX_WAKE_FILTER:-0}
ready_poll=${GW_RPC_READY_POLL:-0}
[[ $ready_poll == 0 || $ready_poll == 1 ]] || {
  echo 'GW_RPC_READY_POLL must be 0 or 1' >&2
  exit 2
}
[[ $wake_filter == 0 || $wake_filter == 1 ]] || {
  echo 'GW_FUTEX_WAKE_FILTER must be 0 or 1' >&2
  exit 2
}
[[ $rpc_profile == 0 || $rpc_profile == 1 ]] || {
  echo 'GW_RPC_PROFILE must be 0 or 1' >&2
  exit 2
}
[[ $rpc_spin_ns =~ ^(0|[1-9][0-9]*)$ && ${#rpc_spin_ns} -le 7 && $rpc_spin_ns -le 1000000 ]] || {
  echo 'GW_RPC_SPIN_NS must be between 0 and 1000000 nanoseconds' >&2
  exit 2
}

module=all
if [[ $# -gt 0 ]]; then
  if [[ $# != 2 || $1 != --module ]]; then
    echo 'Usage: build-runtime.sh [--module core|bionic-dlopen|android-jni|all]' >&2
    exit 2
  fi
  module=$2
fi
case "$module" in
  core) level=0 ;;
  bionic-dlopen) level=1 ;;
  android-jni | all) level=2 ;;
  *)
    echo "Unknown project: $module" >&2
    exit 2
    ;;
esac

native_unwind=${GW_NATIVE_UNWIND_INTEGRATION:-0}
if [[ $native_unwind != 0 && $native_unwind != 1 ]]; then
  echo 'GW_NATIVE_UNWIND_INTEGRATION must be 0 or 1' >&2
  exit 2
fi
if ((level >= 2 && native_unwind)) && [[ -n ${GW_BORROWED_PROVIDER:-} ]]; then
  echo 'Native unwind requires the adopted service rather than a borrowed provider' >&2
  exit 2
fi

carrier=OFF
if ((level >= 2)) && [[ -n ${GW_BORROWED_PROVIDER:-} ]]; then
  if ((rpc_profile)); then
    echo 'BambooJDK requires --module android-jni and direct handoff. Use simpleperf for profiling.' >&2
    exit 2
  fi
  carrier=ON
fi

owner=$module
[[ $owner == all ]] && owner=android-jni
flavor=standalone
[[ $carrier == ON ]] && flavor=borrowed
out=${GW_RUNTIME_OUT:-"$PWD/$owner/build/$GW_ABI/$flavor"}
mkdir -p "$out/generated" "$out/licenses"
out=$(cd "$out" && pwd)
core_build="$PWD/core/build/$GW_ABI"
loader_build="$PWD/bionic-dlopen/build/$GW_ABI"
prefix_path=""
abi_flags=("-DFB_CONTEXTS=$contexts" "-DGW_RPC_PROFILE=$rpc_profile"
  "-DGW_RPC_SPIN_NS=$rpc_spin_ns" "-DGW_FUTEX_WAKE_FILTER=$wake_filter"
  "-DGW_RPC_READY_POLL=$ready_poll")
printf '%s\n' "${abi_flags[@]}" >"$out/generated/abi-flags.txt"
cmake_args=(-DCMAKE_TOOLCHAIN_FILE="$ndk/build/cmake/android.toolchain.cmake"
  -DANDROID_ABI="$GW_ABI" -DANDROID_PLATFORM=android-29
  -DCMAKE_FIND_ROOT_PATH_MODE_PACKAGE=BOTH
  -DCMAKE_C_FLAGS="${GW_HOST_OPT:--O3} -g ${abi_flags[*]}" -DBUILD_TESTING=OFF
  "-DCMAKE_SHARED_LINKER_FLAGS=-Wl,--no-undefined")

build_project() {
  local project=$1
  shift
  local project_build="$PWD/$project/build/$GW_ABI"
  mkdir -p "$project_build/generated"
  cp "$out/generated/abi-flags.txt" "$project_build/generated/abi-flags.txt"
  GW_PROJECT_BUILD="$project_build" "$project/build.sh" "${cmake_args[@]}" \
    -DCMAKE_INSTALL_PREFIX="$project_build/install" \
    -DCMAKE_PREFIX_PATH="$prefix_path" "$@"
  # Recreate only this generated SDK prefix, so deleted public headers and
  # helper classes cannot survive an incremental source/API migration.
  rm -rf "$project_build/install.next"
  cmake --install "$project_build" --prefix "$project_build/install.next"
  rm -rf "$project_build/install"
  mv "$project_build/install.next" "$project_build/install"
  prefix_path="$project_build/install${prefix_path:+;$prefix_path}"
}

# Lower projects do not discover Java, include JNI or build libffi.
build_project core
export GW_CORE_PROJECT="$PWD/core" GW_DLOPEN_PROJECT="$PWD/bionic-dlopen"
export GW_ANDROID_JNI_PROJECT="$PWD/android-jni"
export GW_CORE_PREFIX="$core_build/install" GW_DLOPEN_PREFIX="$loader_build/install"
core/scripts/package-runtime.sh "$out"
if ((level >= 1)); then
  build_project bionic-dlopen
  bionic-dlopen/scripts/package-runtime.sh "$out"
fi
if ((level >= 2)); then
  android-jni/scripts/prepare-build.sh "$ndk" "$ccndk"
  build_project android-jni \
    -DGW_BAMBOO_CARRIER="$carrier" \
    -DGW_NATIVE_UNWIND_INTEGRATION="$native_unwind" \
    -DGW_BINDING_BACKEND="$binding_backend" \
    -DGW_JNI_INCLUDE_DIR="$PWD/android-jni/build/jni-include" \
    -DGW_FFI_INCLUDE_DIR="$PWD/core/build/ffi-android/$GW_ABI/include" \
    -DGW_FFI_LIBRARY="$PWD/core/build/ffi-android/$GW_ABI/lib/libffi.a" \
    -DGW_FFI_LICENSE_FILE="$PWD/core/build/ffi-android/$GW_ABI/share/licenses/libffi/LICENSE"
  android-jni/scripts/package-runtime.sh "$out"
  android-jni/scripts/package-bridge.sh "$out" "$ccndk"
  # An incremental switch from the legacy package must drop its private API.
  if [[ -f "$out/include/jvm_adapter.h" ]]; then
    unlink "$out/include/jvm_adapter.h"
  fi
fi

cp LICENSE "$out/licenses/LICENSE"
printf '%s\n' "abi=$GW_ABI" "projects=$owner" "contexts=$contexts" \
  "binding_backend=$binding_backend" \
  "rpc_profile=$rpc_profile" "rpc_spin_ns=$rpc_spin_ns" \
  "futex_wake_filter=$wake_filter" "rpc_ready_poll=$ready_poll" >"$out/build.properties"
(
  cd "$out"
  find . -maxdepth 2 -type f ! -path './gconv/*' \
    \( -name '*.so' -o -name '*.a' -o -name '*.jar' \) \
    -print0 | sort -z | xargs -0 sha256sum >SHA256SUMS
  if [[ -d gconv ]]; then
    find gconv -type f -print0 | sort -z | xargs -0 sha256sum >>SHA256SUMS
  fi
)
echo "Projects built: $module -> $out"
