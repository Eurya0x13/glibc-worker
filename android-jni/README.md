# glibc-worker android-jni

[English](docs/en/README.md) | [简体中文](docs/zh/README.md)

A bridge using public JNI APIs: real Host VM reference ownership, exceptions, JNI proxies, thread pairing, callbacks/reentry, libffi trampolines and JNI loading lifecycle. Private JRE hooks are outside this project.

`src/host/`, `src/guest/`, `src/common/` and `src/java/` contain Host, GNU service, shared internal protocols and Java helpers; `include/` contains public interfaces.

Host and Guest link their own bionic/GNU libc and libffi. The runtime API runs synchronous JNI calls on the calling carrier with an independent Guest stack and TCB. Guest-created pthreads can attach to the VM. BambooJDK supplies its own `JNIEnv*`. The standalone runtime provides a JNI proxy. The VM-neutral Java helpers provide bridge types, image policy and glibc library staging. See [runtime integration](docs/en/RUNTIME.md) for startup, artifact handshake and signals.

## Standalone build

After installing core and bionic-dlopen, run from this project:

```sh
./build.sh -DCMAKE_PREFIX_PATH="/path/to/loader/install;/path/to/core/install" \
  -DGW_JNI_INCLUDE_DIR=/path/to/neutral-jni-header \
  -DGW_FFI_INCLUDE_DIR=/path/to/bionic-libffi/include \
  -DGW_FFI_LIBRARY=/path/to/bionic-libffi/lib/libffi.a \
  -DGW_FFI_LICENSE_FILE=/path/to/bionic-libffi/share/licenses/libffi/LICENSE \
  -DCMAKE_INSTALL_PREFIX="$PWD/build/install"
cmake --install build
```

Android also needs NDK toolchain options. The JDK builds Java 8 helper JARs only. Outputs include `libgw_android_jni.so/.a`, `android-jni-helpers.jar` and `GlibcWorkerAndroidJni`, exporting `glibc_worker::android_jni`.

`build-guest.sh` separately builds the GNU side from explicit environment paths for the GNU compiler/libffi, installed core/loader headers and JNI headers. Core owns libffi builds and `core/build/ffi-{android,linux}/<ABI>/`; this project consumes explicit paths. Workspace composition supplies those inputs.

## BambooJDK JNI routing

The ARM64 release uses `borrowed/`. For [local builds](../docs/en/BUILD.md),
set `GW_BORROWED_PROVIDER` and build `--module android-jni`. A standalone
build has a separate startup contract and cannot serve borrowed calls.

Call `BambooJDK_StartGuestV1` with the matching bridge and GNU service.
Set `gw_host_bridge_config.flags` to `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`
and `gw_host_runtime_config.borrowed_options` to `GW_HOST_BORROWED_X18`.
HotSpot supplies the JavaThread's `JNIEnv*` and native handles. Its
`GetVersion` determines the table size, including four reserved slots.

| BambooJDK | JNI | Slots | Last entry |
| --- | --- | --- | --- |
| 8 | 1.8 | 233 | `GetObjectRefType` |
| 17 | 10 | 234 | `GetModule` |
| 21 | 21 | 235 | `IsVirtualThread` |
| 25 | 24 | 236 | `GetStringUTFLengthAsLong` |

HotSpot registers ordinary JNI slots, array slots and GNU peer routing in
one `gw_jni_set_carrier_router_v1` call. Missing routes and unknown table
layouts fail startup. Local references stay bound to the calling thread and
local frame. Use global references across threads. Keep the bridge mapped
while generated code can call it.

HotSpot restores the Guest stack and domain after nested entries. The SDK
checks module lifetimes and routes callbacks. Independent GNU threads attach
through the JavaVM facade. Their attached helpers register a peer stack and
thread pointer and remove the route before detaching. See
[array-copy ownership](docs/en/ARRAY_COPY_CACHE.md) and [runtime setup](docs/en/RUNTIME.md).

## Tests and boundaries

`tests/native/` and `tests/java/` own JNI, reference, exception, thread, reentry, SQLite and array fixtures. Real VM integration hosts compose them without copying them into jvm-jni. `tests/check-boundary.py` checks built DSOs/JARs for accidental private JRE implementation.

Real coverage uses Android HotSpot. Public JNI usage does not prove complete ART compatibility. See [loading](docs/en/LOADER_BACKEND.md) and [array-copy caching](docs/en/ARRAY_COPY_CACHE.md).

Bindings, reference/ID slots and registered-class records use [Zig stores](docs/en/ZIG_BINDINGS.md), requiring Zig 0.16.0 to build. Initial capacities are 512, 16,384 and 256, growing in stable 64-slot blocks. The fixed C backend is removed; module capacity remains 64. C thin layers retain public ABI and libffi/JNI execution. Deploy matching Host/Guest artifacts together.

See [contexts and ownership](docs/en/CONTEXTS_AND_OWNERSHIP.md) for thread binding, dynamic contexts/reentry, class handoff and dependency function attribution.

One runtime per process binds one selected VM. It cannot restart after shutdown or quarantine. See [lifecycle and process disposal](docs/en/LIFECYCLE.md) for owner-thread rules, shutdown order, resource retention after timeout and supervision duties.
