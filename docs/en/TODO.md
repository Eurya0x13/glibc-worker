# Project TODO

[English](../en/TODO.md) | [简体中文](../zh/TODO.md)

- [ ] Evaluate targeted C-to-Zig migrations on `experiment/zig-bindings`.
  Preserve the public C ABI and compare correctness, build requirements and performance.
- [ ] Verify hardware `SIGFPE` when an ARM64 device with writable `FPCR.IOE`
  is available.
  [Conditional acceptance](../../core/docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe)

## Same-thread JNI performance

Host and Guest share an address space and exchange synchronous calls through
shared frames. A carrier switches execution domains on the same thread and can
handle reverse JNI callbacks and nested calls. Some cross-thread waits use futex.
The goal is to approach native ARM64 performance while preserving glibc JNI/JNA
compatibility. Verify the reported gap with equivalent workloads, and measure
the mix of argument and payload sizes in real use before prioritizing a path.

### 1. Audit the execution boundary

- [ ] Map the Host-to-Guest and Guest-to-Host call chains with source locations.
  Audit stack switching, register preservation, context setup and restoration,
  signal and exception paths, Guest TLS/DTV resolution, and cross-thread waits.
  Count instructions and identify repeated state checks, thread-state lookups,
  and indirect branches. Check callee-saved GPR/SIMD state, argument and return
  registers, SP, LR, PAC, BTI, and x18 where applicable.
- [ ] Trace shared frames from reservation and initialization through argument
  packing, dispatch, return, and retirement. Check allocations, full clears,
  duplicate copies and resolutions, lock scope, and frame growth on nested
  reentry. Include restoration after errors and unwind.
- [ ] Inventory the tests and benchmarks. End the first round with a
  source-linked architecture audit, a preliminary performance risk report,
  and the baseline test plan. Distinguish code observations, measured costs,
  and hypotheses that still need a benchmark.

### 2. Establish a native baseline and measure each cost

- [x] Add a standalone C benchmark for scalar calls, empty round trips, frame
  reuse, argument packing, synthetic callbacks and reentry, and futex round
  trips. [Run instructions](../../android-jni/docs/en/SDK_TESTS.md#cooperative-call-costs)
- [ ] Complete the comparison matrix. Keep the standalone suite runnable
  without Minecraft or a JVM. Use the existing SDK fixtures for cases that
  require real JNI references, callbacks, or Guest TLS.

  | Case | Work to measure |
  | --- | --- |
  | B0 | Native direct-call baseline with an observable result. |
  | B1 | Empty round trip using the production transition and the applicable carrier wrapper. |
  | B2 | Frame reservation, initialization, push/pop, reuse, growth, and retirement with minimal Guest work. |
  | B3 | Integer, float, pointer, JNI reference, array, buffer, and mixed signatures. Separate conversion and data copying. |
  | B4 | Reverse callback and nested Guest reentry at multiple depths. Separate switches, frame work, reference handling, contention, and restoration. |
  | B5 | Futex wait/wake, mutex, condition variable, cross-thread waiting, and wakeup latency. Record OS scheduling switches separately from domain transitions. |

- [ ] Run warm, repeated batches of 10,000, 100,000, and 1,000,000 calls with
  equal inputs and checked results. Report mean, p50, p95, p99, throughput, and
  CPU time. Identify whether percentiles describe calls or batch averages.
  Track cold setup separately. Use Simpleperf for cycles, instructions, cache
  misses, and scheduler switches where supported. Use Perfetto to attribute
  waits and wakeups. Record device and counter availability with each result.
- [ ] Reuse the existing metrics where possible. Count both transition
  directions, frame pushes/pops and allocations, function and reference
  resolutions, bytes copied, maximum reentry depth, TLS helper calls, and futex
  waits/wakes. Keep counts per thread or carrier and use sampled or batched
  timing to limit overhead.

### 3. Evaluate targeted changes

- [x] Add typed Guest calls for frequent JNI signatures, direct same-thread frame
  handoff, and argument packing sized to the call in both directions. Measure
  `GetLongField` and `SetLongField` through BambooJDK's JNI table on ARM64.
- [ ] Separate ordinary borrowed-carrier switches from full context recovery on
  ARM64. Measure carrier-state publication, register save and restore, and
  return separately. Evaluate a switch that retains the unchanged Android
  thread pointer and a direct ordinary return. Check matching unwind metadata,
  x18 and floating-point state, and signal delivery at the transition
  instructions together. Measure x86_64 separately.
  [Wine ARM64 dispatcher](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/unix/signal_arm64.c#L1914-L1976)
  · [Wine transition-window recovery](https://github.com/wine-mirror/wine/blob/master/dlls/ntdll/unix/signal_arm64.c#L1441-L1460)
- [ ] Separate Guest call specialization from VM-to-Host entry cost. Measure
  the remaining libffi closure, local JNI frame and reference handling after
  Guest specialization. Evaluate a typed Host entry only for validated JNI
  descriptors and calling conventions. Evaluate generated stubs for common
  integer and floating-point signatures with resolved targets. Keep the
  general ABI path for references, arrays, buffers, and complex signatures.
  Preserve exception handling and binding lifetime.
  [Berberis JNI generator](https://android.googlesource.com/platform/frameworks/libs/binary_translation/+/refs/heads/main/jni/gen_jni_trampolines.py#95)
  · [Native bridge admission](https://android.googlesource.com/platform/frameworks/libs/binary_translation/+/refs/heads/main/native_bridge/native_bridge.cc#437)
- [ ] Measure forward argument packing and reverse callback packing separately.
  Evaluate writing arguments and results into the call-owned frame where possible.
  Include separate frames for nested calls and observe lifetime with GNU-thread
  callbacks and concurrent unload in the same candidate.
  [FEX ThunkLibs](https://github.com/FEX-Emu/FEX/blob/main/ThunkLibs/README.md#implementation-outline)
  · [FEX callback dispatcher](https://github.com/FEX-Emu/FEX/blob/main/FEXCore/Source/Interface/Core/Dispatcher/Dispatcher.cpp)
- [ ] Separate object-token and field-ID resolution, reverse JNI transport, and
  actual VM field access. Count primitive reads and writes in the real workload
  before changing this path. Keep field access on the VM's JNI table so the VM
  handles safepoints, field watches and fault recovery.
  [HotSpot 21 ARM64 fast JNI accessors](https://github.com/openjdk/jdk21u/blob/master/src/hotspot/cpu/aarch64/jniFastGetField_aarch64.cpp#L106-L187)
- [ ] Evaluate carrier-local frame reuse and preallocation. Check context setup
  at first admission and steady-state reuse separately. Support frame growth
  and rollback on allocation or callback failure, with independent storage for
  every suspended frame.
- [ ] Check reverse callback and reentry for repeated carrier setup, handle
  resolution, frame allocation, and state restoration. Verify that runtime
  locks are released before calling Host or Guest user code.
- [ ] Compare native Bionic TLS access with borrowed Guest TLS. Measure warm
  reads/writes, DTV lookup, module resolution, and TLS initialization separately.
  Evaluate safe cached state using measurements. Preserve Bionic ownership of
  the physical thread pointer and Guest TLS lifetimes.
- [ ] Check whether ordinary same-thread calls issue futex operations. For
  measured cross-thread costs, isolate contention, redundant wakes, spurious
  wakeups, and wait-state transitions.

For each candidate, document the source locations, measured cause, expected
gain, correctness risks, verification, and rollback. Implement one measured
change at a time and retain the baseline and candidate results. Validate the
ABI, unwind and signal state before reducing saved registers or changing stack
transitions. Preserve allocator ownership, Host/Guest TLS, JNI exceptions,
reference lifetimes, callback order, reentry, and the general dispatch path.
Rerun the applicable signal, exception, reentry, GNU-thread callback, and
close/reload regressions before accepting a performance result.

### 4. Verify the launcher workload

- [ ] Explain the frame-time regression in the BambooLauncher Distant Horizons
  workload. Establish A/A variance, then alternate A/B after Java compilation
  and the LOD workload reach comparable states. Record compilation tiers and
  CPU frequency while the render thread runs. Measure running, runnable, and
  blocked time inside and outside buffer swaps. Correlate long presentation gaps
  with swap, scheduler, and fence events. Record completed LOD jobs and database
  output along the same route.

Require repeatable gains beyond A/A variance, equivalent output, and no
regression in frame tails or completed work. Keep raw logs and samples in local
build directories.

### Paused investigation

- [ ] Diagnose the Scudo abort during Distant Horizons shutdown on ARM64. Trace
  allocation, access and release of native buffers shared across JNI, including
  Zstd direct buffers and raw addresses. Identify the first invalid access or
  release and verify save and return to the title screen for each candidate.
