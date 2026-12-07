# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

## Why JNI overhead persists

1. **Same-thread handoff still uses the old request protocol.** Ordinary
   borrowed carriers already pass frames directly. A reverse call still
   validates and finds its context and frame, packs arguments, records a
   hit, and publishes a request for Host validation, claiming, and
   dispatch. The original Distant Horizons workload on ARM64 made eight
   reverse JNI calls per Zstd decode and about 2.11–2.15 million per
   second across two runs. Both runs recorded zero copied array borrows.
   Small calls amplify the fixed handoff work. The archived samples
   identify hot functions. Individual checks and state writes still
   lack isolated cost measurements.
2. **Several owners admit and clean up one call.** Forward entry updates
   binding activity and module borrows, creates a VM local frame, and
   publishes carrier read admission. Trampolines, ELF images, JNI
   references, and carriers have distinct lifetime requirements. Each
   layer added its own bookkeeping, which ordinary short calls also run.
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

- [ ] Establish a versioned integration with BambooJDK 21 on Android ARM64.
  Keep class-loader and path ownership in HotSpot. Select the Guest module's
  JNI representation before `JNI_OnLoad`, and expose a Guest `JavaVM` and
  per-thread `JNIEnv` that forward to the real VM on the same carrier. Use
  HotSpot's references and IDs throughout initialization, calls, and unload.
- [ ] Bind Guest targets with the actual VM method descriptor. Resolve code
  ownership and choose the ABI entry once for symbol lookup and
  `RegisterNatives`. Add a typed entry for common scalar and reference
  signatures that preserves the VM's register arguments and bypasses Host
  libffi and generic argument packing. Preserve native frames, exceptions,
  safepoints, and interpreter and JIT entry semantics.
- [ ] Add typed reverse entries for field access and critical array borrows
  and releases. Restore the Host stack and `x18`, then call the current real
  JNI table with the VM's original handles. Keep per-activation state for
  nested Java and Guest calls, and define attachment for GNU-created threads.
  Keep the same handle representation on the slower JNI paths.
- [ ] Revoke VM bindings and drain calls, callbacks, and native image users
  before `JNI_OnUnload` and `dlclose`. Roll back provisional registrations
  on failed load. Retain resources and quarantine if retirement cannot be
  proved safe. Allow explicit process-resident bindings to pin code providers
  and omit per-call image lifetime counters while retaining TLS coordination.
- [ ] Validate with unmodified SQLite and Zstd on ARM64. Cover default JAR
  extraction and loading, registration, nested reentry, GC, pending
  exceptions, array release modes, failed-load rollback, and unload/reload.
  Measure forward entry, reverse JNI, and image lifetime overhead separately.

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
