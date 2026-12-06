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

On ARM64, the first router entry restores the platform register `x18` before
dispatch into Host code. When a signal interrupts Host, the router uses the
interrupted register. When it interrupts Guest, the router uses the live Host
continuation saved by the domain switch. Nested Guest signal executions select
their own continuation, including its shadow call stack position. The kernel
signal frame keeps the interrupted register for the return to Guest.
The `arm64_platform_signal` CTest exercises the real router, including a
Host handler that re-enters Guest and receives another Host signal.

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

### ARM64 borrowed carriers that use x18

For an already running ART process, the JNI SDK's `GW_HOST_BORROWED_X18`
option installs an ARM64 kernel signal entry before the live ART and Host
actions. The entry takes its predecessors from the current kernel actions.
It restores the suspended Host `x18` before entering them and keeps the
original `ucontext_t` for kernel return. The prefix masks delivery while
selecting the Host continuation, then applies the predecessor's action mask
and `SA_NODEFER` rule. A nested Host handler uses the live Host register.

The guarded entry classifies synchronous faults using the interrupted stack
and the switch instruction range. An admitted Guest fault can use a scoped
route for its original PC. An unclaimed Guest fault or a fault in a switch
terminates with the original signal number. Host faults and asynchronous
packets retain the preceding Host action. The adopted service applies the
same six-signal classification with the interrupted thread pointer.

The launcher starts the guarded runtime after ART and HotSpot register
their kernel actions and keeps those actions stable through shutdown. Updates
to user handlers behind an unchanged ART action still use ART's registration
interface. Code that directly re-registers kernel actions, or asks ART to
reclaim the kernel entry with `EnsureFrontOfChain`, must wait until the
guarded runtime has shut down. Linux exposes one process-wide disposition
per signal. The SDK verifies its installed entries at startup, carrier
admission and shutdown. A failed verification invalidates further entry into
the guarded runtime, even if the old disposition is restored. See the
[JNI SDK contract](../../../android-jni/docs/en/RUNTIME.md#arm64-guest-code-that-uses-x18).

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
