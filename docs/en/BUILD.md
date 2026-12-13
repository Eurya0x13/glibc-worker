# Workspace builds

[English](../en/BUILD.md) | [简体中文](../zh/BUILD.md)

The four projects independently own CMake builds, installed packages, tests and build directories. Their guides describe standalone builds; workspace scripts only compose dependency order and legacy embedder artifacts.

```sh
GW_ABI=arm64-v8a scripts/build-runtime.sh --module core
GW_ABI=arm64-v8a scripts/build-runtime.sh --module bionic-dlopen
GW_ABI=arm64-v8a scripts/build-runtime.sh --module android-jni
GW_ABI=arm64-v8a scripts/build-runtime.sh --module jvm-jni
```

For an ARM64 BambooJDK 21 manifest with `guest_runtime=1`, select
`--module android-jni`. The flat SDK in `android-jni/build/<ABI>/compat/`
contains the bridge and public helpers without the private adapter. Verify
the archive and the manifest before loading the VM. Keep the matching
bridge mapped for the VM lifetime.

With `guest_hotspot_loader=1`, HotSpot handles JNI library load, symbol
lookup and unload through the ClassLoader path. The direct runtime uses
the loader ABI. It needs no private JRE fingerprint profile. Platform
libraries and VM agents keep their normal lookup rules.

With `guest_inline=1`, the ARM64 VM can generate the Guest stack switch
for eligible compiled integer JNI calls. It negotiates the optional V3
table with the SDK. The JavaThread stores carrier state across nested calls.
The SDK still validates references and isolates the two JNI environments.

With `guest_interpreter=1`, interpreted calls can also use the V3 stack
switch. HotSpot owns the local JNI handle scope for each V3 inline call.
Explicit Guest local frames keep their usual JNI behavior.

With `guest_owner=1`, libjava starts and stops the bridge on a dedicated
daemon. The caller can run application JNI after startup.
With `guest_detach=1` and the SDK export `gw_host_runtime_detach_v1`,
HotSpot tries to release the calling native thread's idle Guest context
before `DetachCurrentThread`. On failure, handle `JNI_ERR` while the
thread is still attached. Other combinations require an explicit
`gw_host_runtime_release_thread` before detach. After stopping
new calls, draining active calls and closing modules, explicitly call
`BambooJDK_StopGuestV1` from any attached thread of the same VM. On
`EBUSY`, retain the mappings and retry after outstanding work finishes.

With `guest_exit=1` the host can instead call `BambooJDK_ArmGuestExitV1(env)`
under the same quiescence conditions, provided shutdown hooks will make no
further Guest calls. `DestroyJavaVM` then attempts one stop after those hooks.
Busy modules remain mapped. Use explicit Stop when the result matters.
This option does not cover `System.exit`, `Runtime.halt` or the end of a
session that reuses the VM.
See the [direct loader test](../../jvm-jni/tests/borrowed/README.md).

The default `all` matches `jvm-jni`. Objects, libraries, generated headers, helper JARs and CMake installations stay under `<project>/build/<ABI>/`. Dependencies come through each project's `install/`; there is no shared installation prefix or upper-layer source compiled into a lower layer.

GNU runtime artifacts use `core/build/glibc-runtime/<ABI>/`; libffi uses `core/build/ffi-{android,linux}/<ABI>/`. JNI generation belongs to `android-jni/build/`; Android applications, JREs and integration results belong to `jvm-jni/build/`. No root build/work/vendor directories are retained. Formatter tools use `scripts/build/tools/`.

Composed core/bionic-dlopen builds need Python, CMake and NDK, but do not invoke javac, read JNI headers or build libffi/JRE. JNI layers additionally need a JDK, matching GNU toolchain and glibc/libffi. Discover NDK through environment configuration or `sdk.dir` in workspace local.properties; do not guess installation paths.

Defaults are initial `GW_CONTEXTS=16` (build range 2..256; runtime growth in groups of 16), `GW_RPC_PROFILE=0`, `GW_RPC_SPIN_NS=20000`, `GW_FUTEX_WAKE_FILTER=0` and `GW_RPC_READY_POLL=0`. Each project keeps its own abi-flags; Host and Guest must use matching layout/configuration.

Host stores require exactly Zig 0.16.0 on the build machine; installed C/C++ SDK consumers do not need Zig. Omit `GW_BINDING_BACKEND` or set `zig`; `c` is rejected. Clear an old CMake cache containing `c` or change it to `zig`. Initial capacities are 512 bindings, 16,384 reference/ID slots and 256 class records, with dynamic growth. Module capacity stays fixed at 64. See [Host stores](../../android-jni/docs/en/ZIG_BINDINGS.md).

`GW_JRE_ADAPTER_HEADER` applies only to jvm-jni and must select a profile matching the running libjava. Without configuration, private hooks cannot be requested. `GW_RUNTIME_OUT` redirects only upper-layer compatibility packaging, not project compilation/installation.

Legacy single-DSO integration consumes `libglibc_bridge.so`, GNU service, helpers and bootstrap from `jvm-jni/build/<ABI>/compat/`; modular integration consumes the four installed packages. Do not load both compositions in one process and duplicate singleton state.

Real VM smoke/coverage belongs to [jvm-jni](../../jvm-jni/docs/en/README.md). Pojav integration is outside the core projects.

For native startup, use the installed SDK and link `glibc_worker::signal_bootstrap`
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
- Run Android smoke and coverage tests on an ARM64 device. The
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

Implementations live in `core/src/bootstrap/`, `bionic-dlopen/src/`, `android-jni/src/{host,guest,common,java}/` and `jvm-jni/src/{native,java}/`. Public JVM adapter headers use `jvm-jni/include/`; internal relocation does not change installed include paths. Generated sources go into project build directories, never back into src.

`android-jni/build.zig` is the sole Zig compilation graph. CMake and test runners invoke `zig build host-store`; Python does not duplicate compiler options. Future migration can follow each project's compile/link/install boundaries. Dependency fetching, JNI table generation, device testing and reporting need not become Zig merely because the build graph changes.
