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

With `GW_HOST_BRIDGE_CONFIG_V2`, the bridge forwards `jre_library_path`
to the optional adapter. The bridge does not infer a private JRE layout.

On ARM64 the VM queries the optional stub tables in `include/jni_vm_adapter.h`
in this order.

| Export | Carrier state |
| --- | --- |
| `gw_jni_get_guest_stubs_v5` | HotSpot publishes and restores the Guest stack and domain. |
| `gw_jni_get_guest_stubs_v3` | The SDK publishes and restores the pair. |
| `gw_jni_get_guest_stubs_v2` | The VM caches the native TLS address on the carrier. |
| `gw_jni_get_guest_stubs_v1` | The wrapper calls the SDK without a TLS cache. |

Try the next export only if the symbol is absent. If a getter returns null,
use ordinary JNI wrappers. Keep the bridge mapped while generated code can
call it. The VM owns the frame. The bridge checks module lifetime and routes
callbacks. Private Guest environments and reference tokens remain the default.

### Optional BambooJDK JNI routing

On ARM64, the SDK selects the table size from HotSpot's `GetVersion`.
The four supported BambooJDK builds expose different JNI revisions.
Counts include the four reserved slots.

| BambooJDK | JNI | Slots | Last entry |
| --- | --- | --- | --- |
| 8 | 1.8 | 233 | `GetObjectRefType` |
| 17 | 10 | 234 | `GetModule` |
| 21 | 21 | 235 | `IsVirtualThread` |
| 25 | 24 | 236 | `GetStringUTFLengthAsLong` |

Shared environments reject unknown table layouts at startup. A private
Guest environment continues to advertise at most JNI 10.

Use matched Host and Guest libraries on Android ARM64 with a VM advertising
`guest_env_router=1`. Set `gw_host_bridge_config.flags` before startup.
All modules in one runtime must use the same reference representation.

- **Shared environment.** Set `GW_HOST_VM_ENV` to expose the borrowed
  JavaThread's own `JNIEnv*` to Guest code. HotSpot routes calls by stack.
  The SDK still translates reference tokens.
- **Shared environment and VM handles.** Set `GW_HOST_VM_ENV | GW_HOST_VM_HANDLES`
  to pass JNI handles, method IDs and field IDs through unchanged. Local
  references obey JNI thread and frame rules. Use global references across
  threads. Token checks cannot catch expired handles in this mode.

With VM handles, HotSpot can offer the optional `gw_jni_set_slot_router_v1`
extension at startup. On a borrowed ARM64 thread HotSpot checks the
environment, owning thread and stack before calling an SDK entry directly.
The SDK selects eligible signatures and reads the live VM function table.
Local frames, array copies and critical access retain their normal handling.
Before GNU TLS teardown the carrier clears its active context. Empty slots,
older VMs and builds that count JNI hits keep their usual dispatch path.

With VM handles, `gw_jni_set_array_router_v1` lets a VM with its own
copy cache service all 16 primitive array Elements slots. The VM sees the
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

The manifest flag `guest_inline_v5=1` advertises VM management of the
Guest stack and domain for compiled and interpreted inline entries.
Stub selection is independent of the reference mode. With
`guest_process_init=1`, the VM initializes ProcessImpl before the bridge
records the process signal dispositions.

## Tests and boundaries

`tests/native/` and `tests/java/` own JNI, reference, exception, thread, reentry, SQLite and array fixtures. Real VM integration hosts compose them without copying them into jvm-jni. `tests/check-boundary.py` checks built DSOs/JARs for accidental private JRE implementation.

Real coverage uses Android HotSpot. Public JNI usage does not prove complete ART compatibility. See [loading](docs/en/LOADER_BACKEND.md) and [array-copy caching](docs/en/ARRAY_COPY_CACHE.md).

Bindings, reference/ID slots and registered-class records use [Zig stores](docs/en/ZIG_BINDINGS.md), requiring Zig 0.16.0 to build. Initial capacities are 512, 16,384 and 256, growing in stable 64-slot blocks. The fixed C backend is removed; module capacity remains 64. C thin layers retain public ABI and libffi/JNI execution. Deploy matching Host/Guest artifacts together.

See [contexts and ownership](docs/en/CONTEXTS_AND_OWNERSHIP.md) for thread binding, dynamic contexts/reentry, class handoff and dependency function attribution.

One runtime per process binds one selected VM. It cannot restart after shutdown or quarantine. See [lifecycle and process disposal](docs/en/LIFECYCLE.md) for owner-thread rules, shutdown order, resource retention after timeout and supervision duties.
