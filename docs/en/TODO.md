# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

## JNI overhead and measurement scope

1. **Compatibility calls still use the request protocol.** Borrowed
   carriers can pass frames directly. Generic reverse calls still look up
   context, pack arguments and publish requests for Host dispatch. With VM
   handles, registered typed entries can call the current JNI table directly.
   The original Distant Horizons workload on ARM64 made eight
   reverse JNI calls per Zstd decode and about 2.11–2.15 million per
   second across two runs. Both runs recorded zero copied array borrows.
   Small calls amplify the fixed handoff work. The archived samples
   identify hot functions.
2. **Each call protects several resources.** Compatibility entries track
   binding activity, module borrows, local frames and carrier admission.
   Inlined HotSpot entries leave local frames to the VM and retain module
   and carrier checks. Trampolines, ELF images, JNI references and carriers
   have distinct lifetimes.
   In an earlier eight-thread original SQLite comparison, cache-line
   isolation reduced the binding counter stage from 226 ns to 71 ns.
   This is evidence of shared write cost for that scalar workload.
3. **Cold operations serialize beyond their resource.** Module loads and
   unloads exclude other active carriers. ELF changes enumerate TLS
   modules again for each carrier and refresh its DTV. One retirement can
   block a FIFO, and the shared reference and ID fallbacks use one lock.
   Load, first call, reference fallback, and steady field access have
   different costs and require distinct attribution.
4. **Local tuning preceded the boundary review.** Same-thread execution
   and concurrent carriers arrived in stages. Each round first proved
   feature correctness and retained much of the old request and lifetime
   machinery. Writing four argument slots directly saved about 0.25 ns
   on ARM64, against a 3.08 ns maximum A/A difference. First establish
   what work can leave the production path, then validate the change
   with a real workload. Gains from changing Distant Horizons belong to
   the mod. Use the original JAR and DSO to assess the bridge.

[Existing measurement entry points](../../android-jni/docs/en/SDK_TESTS.md)

## Implementation boundaries

The Host owns VM entries, JNI references, exceptions, and the process signal
chain. The Guest owns GNU ELF, TLS, threads, and native library execution.
Core owns verified startup and domain switching. The JNI bridge takes
only calls that cross domains and resource borrows both sides must
acknowledge. Use explicit integration contracts for process-shared
resources. Advertise Guest signals and native nonlocal recovery for the
artifacts that implement them.

Use Zig by default for new lifetime state machines, tokens, call frames,
and binding descriptors. Keep the public C ABI and the necessary C and
assembly platform adapters. Verify each item separately. For performance
comparisons use the same original JAR, Guest DSO, LOD inputs, call semantics,
and verifiable output. Change only the bridge and retain artifact identities
and paired samples. Cover exceptions, reentry, thread exit, concurrent
unload, and cleanup failures. Order the work by correctness dependencies.

## Builds, artifacts, and adapters

- [ ] **Unify build identity and publication.** Record Host and Guest
  compiler options, provider capabilities, and matching identifiers
  per ABI and execution mode. Stage the full ELF, JAR, alias, and
  manifest set before publishing it as one artifact. Verify compiler
  gains with equivalent artifacts.
- [ ] **Exercise the shipped Android SDK.** Distinguish evidence
  from Linux/QEMU, Android emulators, and ARM64 devices. Extend ARM64
  release-artifact validation for borrowed calls, x18 and signals,
  unload, and reload.
- [ ] **Align ELF routing, runtime libraries, and JVM adapters.**
  Unify SONAME rules, aliases, and the default runtime inventory.
  Define the routing choice for indirect GNU dependencies. Launchers
  maintain private JVM adapters and provide the bridge with explicit
  load ownership and actual method descriptors.

## Source-level HotSpot JNI integration

This status covers the matching BambooJDK 21 runtime on Android ARM64 with
[VM handles](../../android-jni/docs/en/README.md#optional-bamboojdk-21-jni-routing).
Compatibility modes still support a private environment and reference tokens.

- [x] HotSpot owns class loaders and load paths. The runtime selects the JNI
  environment and reference representation before `JNI_OnLoad`. Borrowed
  carriers use the current thread's real `JNIEnv`. Initialization, calls and
  unload use the same VM handles and IDs.
- [x] Symbol lookup and `RegisterNatives` check code ownership and bind entries
  using actual method descriptors. The ARM64 fast entry forwards registers
  and copies stack argument slots when needed. The VM maintains native frames,
  exceptions and safepoints. Exhausting the stub pool falls back to libffi.
- [x] Field access and critical array acquisition and release restore the Host
  stack and `x18` before calling the current JNI table. Each nested invocation
  saves its own state. GNU-created threads use an attached helper for VM calls.
- [x] Unload blocks new calls and drains active users. The bridge invokes
  `JNI_OnUnload` while the image is mapped, unregisters VM entries, checks
  trampolines and calls `dlclose`. Failed loads roll back provisional
  registrations. Uncertain retirement quarantines the runtime.
- [x] Unmodified SQLite and Zstd JARs exercise extraction, callbacks, GC,
  exceptions, retirement and reload. The [borrowed carrier tests](../../jvm-jni/tests/borrowed/README.md)
  also cover registration, stack arguments, array release modes and JNI
  function table replacement. Image lifetime and steady calls were timed separately.
- [x] With the default Android runtime name, the original SQLite driver loads
  the packaged GNU library via `org.sqlite.lib.path` and `org.sqlite.lib.name`.
  The separate JAR extraction test temporarily selects the standard OpenJDK
  runtime name and restores it after each load.
- [ ] Define code provider ownership for explicit process-lifetime bindings
  before evaluating the cost of removing per-call image accounting.
  Unloadable modules still require borrowing and TLS coordination.

## Other work

- [ ] Verify hardware `SIGFPE` on an ARM64 device with writable
  `FPCR.IOE`. [Conditional acceptance](../../core/docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe)

### Guest and Host allocator audit

Two ARM64 crashes on the `Reference Handler` thread reached `Unsafe_FreeMemory0`
and bionic/Scudo. The matching JRE bytecode points to an internal Cleaner callback,
with `DirectByteBuffer$Deallocator.run()` the leading candidate. Its constructor
records a JVM-allocated base address. `NewDirectByteBuffer` creates a view with no
Cleaner. The crash logs omit the Java callback frame and the allocation history.
The allocating domain and any connection to the BambooJDK changes remain open.

- [ ] Verify pointer ownership from `malloc`, `calloc`, `realloc`, or aligned
  allocation through each JNI handoff to the actual release function. Start
  with Guest allocations reaching Host APIs that take ownership, then check
  Host buffers borrowed by Guest. Check loaded allocator symbol providers,
  base versus interior addresses, and callbacks used by buffer deallocators.
- [ ] Check Zstd's `byte[]` JNI path separately from JVM direct buffers
  released by Cleaner. For arrays, verify pointer identity, capacity, release
  mode, and cleanup across nesting and exit. For direct buffers, distinguish
  `NewDirectByteBuffer` views from JVM-owned allocations and trace explicit
  deallocators. Use the allocation record before interpreting the chunk-header
  address reported by Scudo. The `0x10010` spacing matches an upstream Android
  size class, and `0x02` can be Scudo's internal header tag.
- [ ] Compare Host and Guest field offsets, widths, alignment, and calling
  conventions using their actual toolchains. Cover `fb_call`, `fb_rpc`,
  `jvalue`, `JNINativeMethod`, pointer and length conversions, and the
  `va_list` path. Check raw pointer bits, `errno` and TLS isolation, and
  signal or callback restoration. Use the recorded allocator and allocation
  generation to establish ownership.

### Deferred Zstd and JNI diagnostics

- [ ] **Step 1. Reproduce the uninstrumented baseline.** Use the isolated
  QA instance, original Distant Horizons JAR and GNU Zstd DSO. Verify the
  APK, JRE, bridge, mod and world hashes. Restore the same clean world for
  multiple runs of the fixed workload through save and return to title.
  Record actions, times, PID and fresh crash logs for each run. The existing
  run loaded Zstd and saved successfully, with deviations from the fixed
  workload. Record the outcomes of reproduction attempts individually.
- [ ] **Step 2. Validate early allocator tracking.** Use the draft in the
  isolated QA workspace. Validate the bootstrap allocation lifecycle,
  concurrency and loss reporting in unit tests. Verify bionic/Scudo and GNU
  glibc instrumentation separately from startup and before the first Zstd JNI
  call. Record allocator, operation, raw base pointer, size, allocation
  generation, thread and stack. Record the old pointer and result for
  `realloc`. Retain both original tags when grouping candidate addresses
  and report incomplete capture separately. The draft has been compiled
  for Linux Host glibc. Android instrumentation still needs validation.
- [ ] **Step 3. Correlate the Cleaner callback and allocation on December 8,
  2026.** Use the isolated QA package, original GNU Zstd DSO and the same
  restored world snapshot. In a single `:game` process, record the Cleaner
  callback class and Java stack, the raw pointer at `Unsafe_FreeMemory0` and
  bionic `free`, and allocation events from both Host and Guest. Match the raw
  pointer to its allocation base and generation, and check for `realloc` or an
  earlier release. Establish the pointer's allocator before choosing a JVM change.
  Leave ownership unresolved if the crash is absent or the records are incomplete.
