# Host signal bootstrap

[English](../en/SIGNAL_BOOTSTRAP.md) | [简体中文](../zh/SIGNAL_BOOTSTRAP.md)

Link `glibc_worker::signal_bootstrap` into the native Host executable. It
exports the signal registration entrypoints from that executable and adopts
the inherited signal actions before the Host starts a VM or Guest code. The
same API serves native GNU/Linux and Android hosts. It requires no ROM image
digest or import offsets.

Use this entrypoint when the native executable controls startup before any VM.
For an existing ART process, see [ARM64 borrowed carriers](BORROWED_CARRIER.md)
and the [post-ART synchronous fault API](#synchronous-guest-faults-after-art-startup).

## Link and start

For a launcher using the HotSpot `System.load` adapter, use the installed CMake
packages and link the JNI layers statically into the same executable:

```cmake
find_package(GlibcWorkerJvmJni CONFIG REQUIRED)
target_link_libraries(native_host PRIVATE
  glibc_worker::signal_bootstrap glibc_worker::jvm_jni_static)
```

The static JVM target pulls in the static android-jni and bionic-dlopen
targets. For the public JNI bridge alone, use `glibc_worker::android_jni_static`.
Use a single SDK composition in the process so Guest admission, signal
registration and shutdown share one router.

1. Call `gw_host_signal_bootstrap()` from `signal_bootstrap.h` before loading
   the JVM or creating other application threads. The bootstrap checks that
   the Host's exported symbols own the registration paths. It returns
   `ENOTSUP` if ART, libsigchain or HotSpot is already loaded under its
   standard library name, or if registration interposition is unavailable.
2. Set up any explicitly selected Host notification channels through
   [`signal_channel.h`](SIGNAL_WAITING.md). Start the launcher-selected JVM.
3. Call `gw_host_signal_contract_init(&signals)` after channel setup and
   pass the resulting contract as `gw_host_runtime_config.signals` when
   starting the [JNI runtime](../../../android-jni/docs/en/RUNTIME.md) with
   the JVM's real `JNIEnv`.
4. Quiesce callers, close modules and shut down the JNI runtime. Destroy the
   JVM and quiesce signal recipients, then call `gw_host_signal_restore()` on
   the bootstrap thread. Keep runtime mappings for the process lifetime.

Startup and teardown calls return zero or an errno value. `EALREADY` reports
an active router. `EIO` requires the embedder to dispose of the process.
During teardown, `EBUSY` permits retry after the outstanding owners quiesce.
Host code must register managed signals through the executable's exported
entrypoints. Raw registration syscalls and function pointers obtained directly
from a libc handle bypass this route.

## Synchronous Guest faults after ART startup

For an Android app that has already started ART, link
`glibc_worker::core` and use `host_fault_chain.h` for the Guest synchronous
fault path. This API keeps ART's outer action and allows HotSpot to record a
predecessor while it starts. It needs no ROM profile or private ART offsets.

1. Before starting HotSpot, call `gw_host_fault_chain_install(number)` once
   for each managed fault. Serialize changes to these process-wide actions
   with any other native registration. `ENOTSUP` reports a one-shot predecessor
   or an entry the adapter could not verify. `EIO` reports a failed rollback
   and requires keeping the handler images mapped.
2. On the current Host carrier, hold a reference to the Guest module and
   call `gw_host_fault_chain_publish()` with its executable range and dispatch
   callback. One route per carrier and signal can be active. The entry checks
   the carrier's kernel TID, native thread pointer, positive `si_code` and
   faulting PC. The caller sets up the Guest TLS. The callback receives the
   original native frame and returns normally.
3. Call `gw_host_fault_chain_retire()` before releasing the module, callback
   state or carrier. `EBUSY` revokes future dispatch and allows a retry after
   the current selector or callback has finished. `ENOMEM` leaves the route
   published. A successful retirement releases the handle.
4. Leave the process chain installed across Guest sessions. For terminal
   shutdown, call `gw_host_fault_chain_close()` after all routes retire.
   Keep the entry and the preceding Host handler mapped until process exit
   because HotSpot can retain the entry address.

This interface covers scoped synchronous faults and normal callback return.
Guest asynchronous delivery, wait restart and cross-domain context transfer
use separate paths.

## Launcher-owned JVM integration

**Launchers maintain their own JVM integration.** Select the Android JRE
artifact, preserve its required directory layout, create the JVM with the
appropriate invocation settings, and maintain the native loading route for
that artifact. When using jvm-jni for `System.load`, supply the reviewed
load/find/unload family and exact libjava/libjvm identities. These describe
the selected JRE's private loading interface. See the
[JVM adapter contract](../../../jvm-jni/docs/en/ADAPTER.md).

The [System.load fixture](../../../jvm-jni/docs/en/SYSTEM_LOAD.md) covers
Android app UID bootstrap, Bionic private registrations and same-thread JNI.
The core `signal_bootstrap` CTest covers inherited actions, a preloaded
foreign signal chain and restoration.
