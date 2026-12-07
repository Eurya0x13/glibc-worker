# Borrowed Android carriers

[English](../en/BORROWED_CARRIER.md) | [简体中文](../zh/BORROWED_CARRIER.md)

## Process and thread ownership

On Android, start the game JVM inside the `:game` process that runs
`GameActivity` under ART. The UI can remain in its launcher process and use
the platform's activity launch and result handling. ART, HotSpot, the GNU
loader and Guest JNI share the game PID.

A borrowed carrier keeps bionic's hardware TP and owns a logical GNU thread
descriptor and TLS. AArch64 keeps `TPIDR_EL0` and x86_64 keeps the `%fs` base.
The x86_64 switch reads the live `%fs` base with `ARCH_GET_FS` and uses
`ARCH_SET_FS` when the destination needs a different base.
Prepare the Guest module before lending a carrier.
Retire the carrier while its owning thread is alive and pin executable
mappings until every caller, callback and signal dispatch has retired.
Keep a native GNU owner thread for loader work and pinned code that requires
GNU fixed-offset TLS or writes x18. Cross the boundary with JNI handles
under the bridge's ownership rules.

## Integrating with an existing ART

The launcher owns HotSpot startup, the JRE layout and its adapter profile.
Install the JVM adapter with a HotSpot-owned `JNIEnv` before the first Guest
native load. Use the [borrowed JNI SDK](../../../android-jni/docs/en/RUNTIME.md#borrowed-carriers-in-an-existing-art-process)
for automatic native loading. Use the [post-ART synchronous fault API](SIGNAL_BOOTSTRAP.md#synchronous-guest-faults-after-art-startup)
for scoped Guest faults and the [Host waiting contract](SIGNAL_WAITING.md)
for deadline recovery. Keep arbitrary GNU code subject to ABI admission.

Build the GNU provider with [build-borrowed-runtime.py](../../scripts/build-borrowed-runtime.py)
using the matching domain runtime and `--carrier-compat`. The builder reads
the ABI-specific TLS and lifetime fragments from [core's runtime sources](../../src/runtime/borrowed/).
Use the paired GNU loader and libc from that build.

## SDK lifecycle

Include [borrowed_carrier.h](../../include/borrowed_carrier.h) and link
`glibc_worker::core` into the Host. Use the GNU compiler and `-ldl` to link
the GNU owner program against `lib/libglibc_worker_borrowed_owner_gnu.a`
from the matching Core SDK. The archive contains GNU owner code and uses
the paired GNU libc.

1. Pass the paired loader, library search path and GNU owner program to
   `gw_borrowed_owner_start`. Its return reports thread creation. Wait for
   the application's owner-ready acknowledgement before sending work. Deploy
   a verified program and dependency closure. GNU startup failures after
   thread creation can end the process. The owner, loader and bootstrap stack
   are process-resident after creation.
2. On the GNU owner, `dlopen` the admitted images and gather their nonzero TLS
   module IDs with `dlinfo(RTLD_DI_TLS_MODID)`. Call
   `gw_borrowed_carrier_admit` with the carrier's hardware TP and Linux TID.
   Publish the lease to the carrier after admission. Hold the images through
   JNI calls, registered callbacks and pending signal dispatch. Balance
   `enter` and `leave` on the carrier around Guest execution.
3. Stop accepting new calls, retire registered callbacks and reap pending
   signal dispatch. On the carrier, call `gw_borrowed_carrier_retire` to run
   Guest destructors and detach its logical TP. A call in flight returns
   `EBUSY`. On the GNU owner, call `gw_borrowed_carrier_release` after the
   retirement acknowledgement. Close images only after their final lease and
   all other pins have been released. The owner can then admit the same live
   Host thread again with a new ticket. An uncertain teardown reported as
   `EOWNERDEAD` requires retaining the resources and disposing of the process.

The application owns synchronization, image policy and JNI registration.
The [signal broker](../../src/domain/borrowed-signal-broker.h) binds the logical
mask and dispatches signals on a carrier. [Native recovery](../../src/domain/borrowed-recovery.h)
tracks saved targets while the JNI layer retires [managed resources](../../../android-jni/src/host/recovery-resources.h).

## Borrowed-carrier signal waits

During admission, the broker binds GNU's logical mask to the receiving
carrier. Signal registration and mask changes use the Guest's state.
The private notification preserves the native mask of the interrupted
Host. Kernel job-control actions remain shared. The six synchronous fault
signals use the scoped fault API and the VM retains its native handlers.

The broker uses the same consuming and descriptor hooks as the startup
runtime. `sigpending`, `sigwait`, `sigwaitinfo`, `sigtimedwait` and
`sigsuspend` use the logical queue and mask. Guest `signalfd` readiness
uses the caller's thread and process queues, including duplicate
descriptors and the GNU `poll`, `select` and `epoll` entrypoints.
When an unrelated handler runs, a blocking signal-descriptor read uses
the selected action's `SA_RESTART` flag. Consuming waits and descriptor
multiplexing still report `EINTR` as appropriate. An ordinary kernel
syscall sees the private transport's kernel restart policy.

Run the [embedded Snappy test](../../tests/embedded-jni/README.md)
with `--carrier-compat` to verify API results, the notification during
each blocked call, and the invariance of the Host mask. [Kernel signal restart and delivery](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/kernel/signal.c) · [Kernel signalfd](https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c)

## Host waits and fault recovery

On the verified Android JRE 17 builds, Guest delivery inside `Thread.sleep`,
`Object.wait`, `CountDownLatch.await` and a timed loopback socket read preserves
the original timeout. The validation checks the carrier's kernel wait before
sending the signal, then checks the Guest handler and a later JNI call.

A native timed `recv` with `SO_RCVTIMEO` can still report `EINTR`. For a
Host-owned receive path with a deadline, use `gw_host_poll` to wait for
readiness, then use a nonblocking receive. A timeout leaves the socket's
shared options intact. [Host waiting contract](SIGNAL_WAITING.md)

The post-ART fault test checks that Guest and Host recover at their own fault
PCs and that HotSpot still handles a truncated mapped file. Native controls on
both architectures cover `SIGSEGV`, `SIGBUS`, `SIGILL`, `SIGTRAP` and a
kernel-generated `SIGSYS`. The x86_64 test also verifies a hardware `SIGFPE`.

### ARM64 hardware SIGFPE

Hardware `SIGFPE` is a conditional acceptance item. The test sets
`FPCR.IOE` on the carrier thread and reads it back to determine the device's
trap capability.

- If `IOE` reads back as `1`, an invalid floating-point instruction must
  raise a synchronous `SIGFPE` at the fault PC. The signal must reach the
  handler and execution must recover. A passing report records
  `fault_source=native-fault` and `kernel_fault_verified=true`.
- If `IOE` reads back as `0`, hardware acceptance is inapplicable on that
  device. The test checks `FPSR.IOC` and verifies software delivery and
  recovery with a self-queued `SIGFPE`. A pass covers the software path
  only and records `fault_source=self-queued-control` and
  `kernel_fault_verified=false`.

[Arm floating-point control register](https://support.arm.com/documentation/ddi0601/2023-12/AArch64-Registers/FPCR--Floating-point-Control-Register)

## Coverage

The [embedded JNI suite](../../tests/embedded-jni/README.md) exercises the
original Snappy image with BambooJDK 8, 17, 21 and 25 on ARM64 and x86_64.
It covers the three loading routes, general-dynamic TLS, both TLSDESC paths,
private waits, signals and managed recovery on the borrowed carrier.
The embedded suite also tests LZ4 Java 1.8.0. The [borrowed JNI SDK test](../../../jvm-jni/tests/borrowed/README.md)
tests the original Snappy and Zstd address and buffer calls on the calling VM
thread, with automatic JAR extraction and two class-loader lifecycles.

The [native library catalog](../../tests/native-catalog/README.md) tests LZ4,
Snappy, Zstd, SQLite and RocksDB inside a native Host process on both ABIs.
That catalog uses a real GNU owner to exercise the release ELF files at the C
boundary. The embedded suite exercises a live JVM `JNIEnv`.
The catalog's `--carrier-lifecycle` case also executes LZ4 and Zstd release
exports on the same borrowed Host thread over four admissions, checking GNU
thread-key callbacks, concurrent close rejection, image unload and stale tickets.

The ARM64 validation package ran Minecraft 1.20.1 Fabric with JRE 17 and the
unmodified Snappy 1.1.10.12 DSO. It verified automatic `System.load`, an
address-based JNI call on the render-thread carrier, save, normal exit and
reopening the same world in a new game PID.

The [BambooLauncher game fixture](../../../jvm-jni/tests/bamboo-game/README.md)
checks delivery on the render thread at startup and inside a loaded world.
Handler-local `siglongjmp` and `setcontext` resume on the Guest stack. The
GNU libc mask helpers look up their state using the logical GNU TLS base. The fixture checks ordinary process
signal coalescing, realtime payload order, and an external Host signal of the
same number. The in-world probe drops Snappy's class loader while a Guest handler is
active. Once HotSpot begins the unload, the handler returns, the admitting
thread retires the broker and detaches its finished GNU TLS, and the loader
can retire its module handle while the render thread continues running.

Use the [ARM64 fixture index](../../tests/arm64-carrier/README.md) for carrier,
ART event, JNI, signal and retirement tests. The [JVM loading guide](../../../jvm-jni/docs/en/SYSTEM_LOAD.md)
describes load routing and the separate native app-UID controls.
