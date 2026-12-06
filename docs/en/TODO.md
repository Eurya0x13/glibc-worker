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

## 1. Loading and retirement

- [x] **1. Unify failed-load rollback.** Separate internal initialization
  access from external execution admission. Stop new execution and check
  outstanding borrows before revoking registrations and closing the ELF.
- [x] **2. Unify close status.** Let `JNI_OnUnload` revoke its own
  registrations. Propagate errors from VM unbinding, Zig trampoline
  retirement, and ELF close. Retain resources and quarantine when safe
  reclamation cannot be established.
- [x] **3. Cover concurrent close and stop.** Include probes and observers
  in the lifetime of in-flight operations. Check observer locking so
  callers can safely release configuration context after stop returns.
- [x] **4. Separate registration ownership from code provenance.** Record
  the actual ELF provider's generation and lifetime guarantee. Define
  which providers live through `DT_NEEDED` and which are managed
  separately.
- [x] **5. Narrow load and unload coordination.** Separate module
  retirement, owner management, and TLS publication. Allow retirement
  to make progress, avoid FIFO head-of-line blocking, and reduce repeated
  enumeration and refresh across carriers. Verify that old DTVs remain
  safe to access before narrowing reclamation.

## 2. JNI handoff

- [x] **6. Shorten ordinary same-carrier reverse JNI.** Distinguish
  direct handoff, cross-thread notification, and recoverable calls.
  Reuse the validated context and frame at the current depth. Eliminate
  verified redundant publication and lookup. Start with field reads
  and writes and array borrow and release from the original Zstd
  workload, calling the real `JNIEnv` table.
- [x] **7. Consolidate forward JNI lifetime handling.** Document the
  owners and release conditions for trampolines, images, carriers, and
  VM local references. Common signatures can use prebound entries.
  Preserve JNI local frames, exceptions, and possible native reentry
  when simplifying the ordinary return path.
- [x] **8. Shrink shared reference and ID lock regions.** Keep
  carrier-local tokens and the warm field-ID cache. Move reflection,
  declaring-class lookup, and parameter metadata work to paths that
  need it. Unify explicit and automatic unregister transactions to
  reduce VM calls under lock and scans of historical capacity.
- [x] **9. Make the Guest pthread contract explicit.** Document the
  Host helper's thread identity, callback semantics, and wait costs
  separately. Identify the ELF executor from its origin and route
  GNU owner operations consistently.
- [x] **10. Unify signature and protocol capacity handling.** Separate
  symbol names from method descriptors and reuse parsed plans. Address
  the current limits of 32 arguments, a 256-byte descriptor field, and
  64 methods per registration. Report capacity boundaries explicitly
  and cover valid VM signatures and nested calls.

## 3. Core and runtime capabilities

- [x] **11. Validate the protocol before accessing variable layouts.**
  Use a stable startup record to check Host/Guest artifact identities,
  capacity, and ABI. Report readiness and failure through one channel.
- [x] **12. Separate production from fixture capabilities.** Remove
  conformance symbol hooks from production loading and fixture state
  from the shared layout. Document and test actual artifacts for the
  borrowed SDK, optional recovery, and fixtures separately.
- [x] **13. Unify GNU owner and context construction.** Put process-wide
  owner state, startup acknowledgement, and per-architecture context
  layout in core. Give JNI explicit entry points and remove manual
  register-array indices across layers.
- [x] **14. Complete TLS ownership.**
  - [x] Validate carrier leases, hardware TP, and the exclusive transaction
    that makes refresh safe.
  - [x] Define which DSO pins and retires C++ `thread_local` destructors,
    or reject images outside that capability on admission. Distinguish
    ELF attestation from ABI, dependency, and TLS review.
- [x] **15. Unify fault ownership.** Make real routing follow the
  Host/Guest fault contract for `SIGTRAP`, `SIGSYS`, and switch
  windows. Give Host integration ownership of signal registration,
  x18 protection, and invalidation.
- [x] **16. Repair the diagnostic path.** Verify diagnostic initialization
  during borrowed-carrier admission. Identify instrumented and release
  artifacts separately and exercise the applicable SDK.

## Zig ownership and performance work

Use profiling on the original workload to identify a material bottleneck
before selecting another path for Zig. Measure the isolated cost and verify
equivalent outputs. Use typed ownership, slices, error sets, and scoped
cleanup where they express the contract. Preserve the public ABI,
error semantics, and Host/Guest runtime boundaries.

- **Core.**
  - [x] Move GNU carrier admission and TLS snapshot ownership to Zig.
  - [x] Validate and plan the pinned ELF interpreter's load segments in Zig.
  - [x] Move interpreter mapping rollback and initial stack construction to Zig.
  - [x] Move pending signals, recipient indexes, action selection, quiescence
    state, descriptor leases, and epoll registration ownership to Zig.
  - [x] Move Guest poll/select buffer planning and readiness projection to Zig.
  - [x] Move Host native continuation records and transfer state to Zig.
- **bionic-dlopen.**
  - [x] Move ELF routing to a bounded Zig parser.
  - [x] Consolidate module generations, scopes, and borrow counts in the
    Zig registry.
  - [x] Move JNI registration owner and provider scopes and deferred
    retirement scheduling to Zig.
  - [x] Migrate Guest image identity and dependency lookup bookkeeping.
  - [x] Move backend lifecycle, in-flight operation admission, and last
    committed handle tracking to Zig.
- **android-jni.**
  - [x] Move primitive array leases and their JNI adapters to Zig.
  - [x] Move Host command-frame preparation and retirement to Zig.
  - [x] Move carrier-local JNI references to Zig and avoid shared-table locks
    for their allocation, lookup, and cleanup.
  - [x] Move provisional load and ordered unload transactions to Zig.
  - [x] Move the Guest JNI call plan cache and borrowed-carrier admission to
    Zig.
  - [x] Move Guest continuation ownership to Zig and validate the native
    recovery path on Linux, ARM64 Android, and x86_64 Android.
  - [x] Move Host lifecycle, stable slot publication, and shutdown ordering
    to Zig.
- **jvm-jni.**
  - [x] Move reviewed profile and loader-family data to Zig.
  - [x] Move installation, residency, and hook restoration to Zig.
  - [x] Move per-call loading, lookup and retirement behind the VM ABI.
Validate replaced entry points on Linux and both Android SDK targets.
Run device regressions for changed platform paths and remove superseded C
implementations after verification.

## 4. Builds, artifacts, and adapters

- [ ] **17. Unify build identity and publication.** Record Host and Guest
  compiler options, provider capabilities, and matching identifiers
  per ABI and execution mode. Stage the full ELF, JAR, alias, and
  manifest set before publishing it as one artifact. Verify compiler
  gains with equivalent artifacts.
- [ ] **18. Exercise the shipped Android SDK.** Distinguish evidence
  from Linux/QEMU, Android emulators, and ARM64 devices. Extend ARM64
  release-artifact validation for borrowed calls, x18 and signals,
  unload, and reload.
- [ ] **19. Align ELF routing, runtime libraries, and JVM adapters.**
  Unify SONAME rules, aliases, and the default runtime inventory.
  Define the routing choice for indirect GNU dependencies. Launchers
  maintain private JVM adapters and provide the bridge with explicit
  load ownership and actual method descriptors.

## Other work

- [ ] Verify hardware `SIGFPE` on an ARM64 device with writable
  `FPCR.IOE`. [Conditional acceptance](../../core/docs/en/BORROWED_CARRIER.md#arm64-hardware-sigfpe)

### Paused investigation

- [ ] Diagnose the Scudo abort during Distant Horizons shutdown on ARM64.
  Trace allocation, access, and release of native buffers shared across JNI,
  including Zstd direct buffers and raw addresses. Locate the first invalid
  access or release and verify that each candidate can save and return to
  the title screen.
