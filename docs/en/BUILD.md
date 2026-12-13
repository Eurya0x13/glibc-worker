# Workspace builds

[English](../en/BUILD.md) | [简体中文](../zh/BUILD.md)

## BambooJDK on Android ARM64

The release archive contains `borrowed/` and the relocated CMake packages
`prefixes/core`, `prefixes/dlopen` and `prefixes/android_jni`. Deploy the
bridge, service, GNU libraries and helpers from the same build. Keep the
bridge mapped until VM shutdown. To build from source, run from the repository
root with a fresh provider directory and the GMP, MPFR and MPC development
packages installed.

```sh
export GW_ABI=arm64-v8a
core/scripts/build-glibc.sh
baseline=$(python3 core/scripts/build-domain-runtime.py --abi "$GW_ABI")
provider="$PWD/core/build/arm64-v8a/borrowed-provider"
python3 core/scripts/build-borrowed-runtime.py --abi "$GW_ABI" \
  --carrier-compat --sdk-runtime "$baseline" "$provider"
GW_BORROWED_PROVIDER="$provider" GW_PACKAGE_LIBSTDCXX=1 \
  scripts/build-runtime.sh --module android-jni
```

The default package directory is `android-jni/build/arm64-v8a/borrowed/`.
Use `BambooJDK_StartGuestV1` with `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`
and `GW_HOST_BORROWED_X18`. HotSpot registers slot, array and peer routing
together through `gw_jni_set_carrier_router_v1`. It manages native library
loading, symbol lookup and ClassLoader unload. Stop new JNI calls and drain
pending work before `BambooJDK_StopGuestV1`. On `EBUSY`, keep the mappings
and retry when idle. See [the startup contract](../../android-jni/docs/en/RUNTIME.md)
and [the device fixture](../../jvm-jni/tests/borrowed/README.md).

## Other build targets

Use `--module core` or `--module bionic-dlopen` for the lower layers.
For standalone same-thread use, omit `GW_BORROWED_PROVIDER` and run
`scripts/build-runtime.sh --module android-jni`. Its default output is
`android-jni/build/arm64-v8a/standalone/`. `GW_RUNTIME_OUT` redirects the
package only. Each project's installation stays under `build/arm64-v8a/install/`.

GNU runtime artifacts use `core/build/glibc-runtime/<ABI>/`; libffi uses `core/build/ffi-{android,linux}/<ABI>/`. JNI generation belongs to `android-jni/build/`; Android applications, JREs and integration results belong to `jvm-jni/build/`. No root build/work/vendor directories are retained. Formatter tools use `scripts/build/tools/`.

Composed core/bionic-dlopen builds need Python, CMake and NDK, but do not invoke javac, read JNI headers or build libffi/JRE. JNI layers additionally need a JDK, matching GNU toolchain and glibc/libffi. Discover NDK through environment configuration or `sdk.dir` in workspace local.properties; do not guess installation paths.

Defaults are initial `GW_CONTEXTS=16` (build range 2..256; runtime growth in groups of 16), `GW_RPC_PROFILE=0`, `GW_RPC_SPIN_NS=20000`, `GW_FUTEX_WAKE_FILTER=0` and `GW_RPC_READY_POLL=0`. Each project keeps its own abi-flags; Host and Guest must use matching layout/configuration.

Host stores require exactly Zig 0.16.0 on the build machine; installed C/C++ SDK consumers do not need Zig. Omit `GW_BINDING_BACKEND` or set `zig`; `c` is rejected. Clear an old CMake cache containing `c` or change it to `zig`. Initial capacities are 512 bindings, 16,384 reference/ID slots and 256 class records, with dynamic growth. Module capacity stays fixed at 64. See [Host stores](../../android-jni/docs/en/ZIG_BINDINGS.md).

For standalone startup, use the installed SDK and link `glibc_worker::signal_bootstrap`
with the required static JNI target. See the [bootstrap guide](../../core/docs/en/SIGNAL_BOOTSTRAP.md).

## GitHub Actions

[CI](../../.github/workflows/ci.yml) runs for pushes and pull requests to
`main` and can be dispatched manually.

- Linux x86_64 and ARM64 run the core and loader CTest suites and upload JUnit
  reports per architecture. Linux x86_64 also checks documentation and cache
  cleanup.
- Desktop HotSpot tests exercise the loader adapters on JRE 8, 11, 17, 21 and
  25, signal registration reclamation on JDK 17, and test result recovery.
- Linux runs JNI resource and failure handling tests under ASan/UBSan.
- A native ARM64 Linux runner uses the GNU runtime and headers from the
  Android build for signal, JNI and `System.load` tests across two libc domains.
- Run the [BambooJDK fixture](../../jvm-jni/tests/borrowed/README.md) on an ARM64 device. The
  [embedded JNI suite](../../core/tests/embedded-jni/README.md) exercises
  Snappy, Zstd, LZ4, TLS and signal handling with BambooJDK 8, 17, 21 and 25.

The Android build cross-compiles `arm64-v8a` and links C/C++ consumers against
the relocated SDK. The `glibc-worker-android-arm64-v8a` artifact contains a
checked archive, its SHA256 file and the source commit record.
Tagged releases publish the archive from the successful `main` CI run for
that commit. Verify the `.sha256` file before extracting the archive.
[GitHub Releases](https://github.com/Eurya0x13/glibc-worker/releases)

## Cleaning generated caches

Preview obsolete glibc source/object caches, then apply the same policy:

```sh
python3 scripts/clean-cache.py
python3 scripts/clean-cache.py --apply --json core/build/cleanup-result.json
```

The cleaner retains the current ordinary runtime sources and the most recently
published domain runtime source generation for each ABI. Use
`--keep-domain-builds 2` to retain two domain generations per ABI, or
`--keep core/work/<build-directory>` to protect a specific source tree. Only
recognized, Git-ignored caches under `core/work/` are eligible. Tracked files,
active build trees and symlink roots are refused. Run between builds; this tool
cannot prevent an unrelated build from starting after its process check.

Published runtime binaries, libffi, JREs, downloaded dependencies and test
results are retained. Removing old source/object trees can make rebuilding an
old runtime slower. The JSON report records each completed deletion, including
partial progress if cleanup fails. Running without `--apply` deletes nothing.

## Source layout and build migration

Implementations live in `core/src/bootstrap/`, `bionic-dlopen/src/`, `android-jni/src/{host,guest,common,java}/` and `jvm-jni/src/{native,java}/`. Linux JVM adapter headers use `jvm-jni/include/`; internal relocation does not change installed include paths. Generated sources go into project build directories, never back into src.

`android-jni/build.zig` is the sole Zig compilation graph. CMake and test runners invoke `zig build host-store`; Python does not duplicate compiler options. Future migration can follow each project's compile/link/install boundaries. Dependency fetching, JNI table generation, device testing and reporting need not become Zig merely because the build graph changes.
