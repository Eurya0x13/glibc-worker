# glibc-worker android-jni

[English](docs/en/README.md) | [简体中文](docs/zh/README.md)

A bridge using public JNI APIs: real Host VM reference ownership, exceptions, JNI proxies, thread pairing, callbacks/reentry, libffi trampolines and JNI loading lifecycle. Private JRE hooks are outside this project.

`src/host/`, `src/guest/`, `src/common/` and `src/java/` contain Host, GNU service, shared internal protocols and Java helpers; `include/` contains public interfaces.

Host and Guest link their own bionic/GNU libc and libffi. The runtime API runs synchronous JNI calls on the calling carrier with an independent Guest stack and TCB. Guest-created pthreads can attach to the VM. Guest JavaVM/JNIEnv are bridge interfaces. The VM-neutral Java helpers provide bridge types, image policy and glibc library staging. See [runtime integration](docs/en/RUNTIME.md) for startup, artifact handshake and signals.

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

## Optional VM adapter

`include/jni_vm_adapter.h` defines install/restore hooks registered before bridge initialization. They are invoked only for `GW_HOST_VM_ADAPTER`; requesting it without registration fails. The old JRE17 naming alias was removed. Private implementation and pinned profiles belong to jvm-jni.

Existing protocols, exports and public JNI loader ABI are retained. The historical `jre_library_path` field in host configuration v2 is forwarded only to the optional adapter; this project does not infer private JRE layouts from it.

On ARM64 a VM can query the optional stub tables in the same header. Query
V5 first, then V3, V2 and V1 in order when a symbol is absent. If the
selected getter returns null, use ordinary JNI wrappers. The VM must keep the
bridge mapped while generated code may call it. V3 exposes per-carrier
TLS and nested Guest stack state. The VM owns the frame. The bridge checks
module lifetime and routes callbacks. Private Guest environments and
reference tokens remain the default.

### Optional BambooJDK 21 JNI routing

Use matched Host and Guest libraries on Android ARM64 with a VM advertising
`guest_env_router=1`. Set `gw_host_bridge_config.flags` before startup.
All modules in one runtime must use the same reference representation.

- V16 uses `GW_HOST_VM_ENV`. A borrowed JavaThread exposes its own
  `JNIEnv*` to Guest code. HotSpot routes calls by stack. Reference tokens
  stay enabled.
- V17 uses `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`. JNI handles, method IDs
  and field IDs pass through unchanged. Local references obey the original
  JNI thread and frame rules. Use global references across threads. Token
  checks cannot catch expired handles in this mode.

For V17 the VM can offer the optional `gw_jni_set_slot_router_v1`
extension at startup. On a borrowed ARM64 thread HotSpot checks the
environment, owning thread and stack before calling an SDK entry directly.
The SDK selects eligible signatures and reads the live VM function table.
Local frames, array copies and critical access retain their normal handling.
Before GNU TLS teardown the carrier clears its active context. Empty slots,
older VMs and builds that count JNI hits keep their usual dispatch path.

An optional `gw_jni_set_array_router_v1` offer lets V17 pass all 16
primitive Elements slots to a VM with its own copy cache. The VM sees the
original get and release calls through the live JNI table. The SDK then
disables its own pools for the whole runtime, including attached helpers.
Without the offer, the SDK keeps its existing array policy. See
[array-copy caching](docs/en/ARRAY_COPY_CACHE.md) for the selection and diagnostics.

Independent GNU threads attach through the JavaVM facade. With routing
enabled and `guest_peer_router=1`, the attached helper registers the GNU
thread's stack and thread pointer with HotSpot. The GNU thread receives
the helper's real `JNIEnv*`. Calls still run through the helper. It removes
the route before releasing its local frame and detaching. In handle mode
an attach can supply a global reference to a Java thread group. Older VMs
keep the private environment. Borrowed threads retain internal callback
state. Requesting handles alone or routing without VM support fails startup.

When both sides support stub table V5 (`guest_inline_v5=1`), HotSpot owns
publication and restoration of the active Guest stack and domain in both
compiled and interpreted inline entries. V3 keeps the SDK-managed pair.
Stub selection is independent of the reference mode. With
`guest_process_init=1`, the VM initializes ProcessImpl before the bridge
records the process signal dispositions.

## Tests and boundaries

`tests/native/` and `tests/java/` own JNI, reference, exception, thread, reentry, SQLite and array fixtures. Real VM integration hosts compose them without copying them into jvm-jni. `tests/check-boundary.py` checks built DSOs/JARs for accidental private JRE implementation.

Real coverage uses Android HotSpot. Public JNI usage does not prove complete ART compatibility. See [loading](docs/en/LOADER_BACKEND.md) and [array-copy caching](docs/en/ARRAY_COPY_CACHE.md).

Bindings, reference/ID slots and registered-class records use [Zig stores](docs/en/ZIG_BINDINGS.md), requiring Zig 0.16.0 to build. Initial capacities are 512, 16,384 and 256, growing in stable 64-slot blocks. The fixed C backend is removed; module capacity remains 64. C thin layers retain public ABI and libffi/JNI execution. Deploy matching Host/Guest artifacts together.

See [contexts and ownership](docs/en/CONTEXTS_AND_OWNERSHIP.md) for thread binding, dynamic contexts/reentry, class handoff and dependency function attribution.

One runtime per process binds one selected VM. It cannot restart after shutdown or quarantine. See [lifecycle and process disposal](docs/en/LIFECYCLE.md) for owner-thread rules, shutdown order, resource retention after timeout and supervision duties.
