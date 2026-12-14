# JNI loading API and embedder integration

[English](../en/LOADER_BACKEND.md) | [简体中文](../zh/LOADER_BACKEND.md)

This layer adapts JNI lifecycle/call rules to bionic-dlopen's C backend. Complete Guest loader/libc domains load GNU libraries; never execute a GNU pointer directly in the bionic domain.

## Responsibilities

| Component | Responsibility |
| --- | --- |
| include/loader_backend.h | v1 JNI loading table, explicit descriptors, structured errors |
| host/loader_backend.c | JNI version/descriptor checks and C transport/JNI result adaptation |
| host/loader_transport.c, host/command.c | Load/unload phases, exception preservation, RPC publication |
| include/host_bridge.h | Public Host configuration/lifecycle |
| include/jni_vm_adapter.h | VM carrier routing and entry stubs |
| host/image_policy.c, GuestImages | Match original bytes to deployed images or explicit direct paths |
| guest/ | GNU JNI proxies, loading and RPC service |

[bionic-dlopen](../../../bionic-dlopen/docs/en/README.md) owns handle generations, duplicate inodes, states, borrows and close waits. Private NativeLibraries hooks/reflection belong to [jvm-jni](../../../jvm-jni/docs/en/ADAPTER.md).

## Query and calls

```c
const struct gw_loader_api_v1 *api =
    gw_loader_query(GW_LOADER_ABI_V1, sizeof(struct gw_loader_api_v1));
```

Check NULL, ABI and size. JNIEnv must belong to the current attached thread and selected real VM, never another thread/VM.

| Operation | Contract |
| --- | --- |
| open(env, path, flags, &library, &error) | AUTO uses GNU ELF markers; explicit GUEST requires caller-confirmed GNU ABI. Success returns logical handle/JNI version |
| find(env, handle, symbol, descriptor, &entry, &error) | Complete descriptor such as (J)J; returns a bionic Host trampoline |
| close(env, handle, &error) | Reject new borrows, wait for existing calls, perform Guest OnUnload/dlclose and registration cleanup |
| owns_handle(handle) | Recognizes retired Guest tags to prevent bionic fallback |
| module_state(handle) | loading=1, live=2, closing=3, stale=-1; diagnostic only |

GW_PASS permits platform continuation; GW_OK means Guest handled it; GW_NOT_FOUND means missing symbol only; GW_ERROR stops the operation without bionic retry of the same GNU file. Preserve existing Java exceptions.

AUTO malformed/unsupported ELF returns IMAGE; classifier bounds return CAPACITY; both are ERROR. PASS requires successful parsing without GNU markers. Uncertainty is not platform-loadability.

Paths, symbols, and descriptors are borrowed for the duration of each call.
Supply the method's actual JVM descriptor because the bridge cannot verify an
arbitrary ELF prototype. Synchronize calls with unload and stop using cached
trampolines after close.

## Startup and shutdown

BambooJDK uses [VM-managed startup](RUNTIME.md#borrowed-carriers-in-an-existing-art-process).
The standalone same-thread workflow follows these steps.

1. Bootstrap the Host signal router before starting the target VM.
2. Make the Java helpers visible.
3. Call `gw_host_runtime_start` on the lifecycle thread with the target VM environment, image policy, signal contract and matching GNU runtime.
4. Admit module loads after startup succeeds. Close the modules and quiesce calls before calling `gw_host_runtime_shutdown` on the lifecycle thread.

Loading/live/closing modules block stop. Native trampolines, find and registration publication hold thread-owned scopes recording all ancestors and recursion, including synchronous callbacks. Returns and exception unwinds release them. Closing a held ancestor returns BUSY before CLOSING. Innermost module metadata is not complete borrow history.

While holding any scope, closing another actively borrowed target also returns BUSY, preventing mutual callback waits. Leave callback/scopes before retry; never spin inside them. Scope-free lifecycle threads may wait; unborrowed targets may close.

This is not general deadlock detection: pin-only cycles, OnUnload/transport and user waits remain caller-owned. Borrow counts do not cover arbitrary background threads; stop/join those explicitly. See [execution rules](../../../bionic-dlopen/docs/en/EXECUTION_SCOPES.md).

One configuration, Guest and target VM are supported per process. There is no general full retry after initialization failure or GNU mapping destruction/recreation API. Dispose an isolated process when recovery is unsafe. Shutdown does not call DestroyJavaVM. See [lifecycle](LIFECYCLE.md).

<a id="卸载与失败隔离"></a>
## Unload and quarantine

Close drains module borrows and keeps the image mapped for `JNI_OnUnload`.
The synchronous unload hook may unregister classes still owned by its
module. The Zig transaction then checks remaining VM unregistrations,
trampoline quiescence, Guest `dlclose`, and trampoline retirement in order.
The first failed stage stops cleanup and gives the caller a quarantine
diagnostic. Deferred close reports the same result to the retirement
executor. A successful enqueue acknowledges scheduling.

The retirement worker takes any module whose borrows have drained. An
earlier queued module can remain pinned while a ready one is closed.
The GNU owner still serializes ELF mutation and the resulting TLS
publication. It snapshots the TLS module list once and reuses the list
across the carrier leases. A previously prepared lease needs no update
when the GNU DTV generation is unchanged. Changed generations are prepared
before reopening admission. The writer still excludes foreign carrier
execution while the owner can replace a DTV or free stale TLS blocks.

During `JNI_OnLoad`, the initialization thread can synchronously call a
registered method from that image. Other threads can enter after commit.
On rejection, the loader revokes initialization admission and checks for
outstanding borrows before the bridge unregisters VM entries. The Zig
registry frees private closures and keeps closures from an exposed module
generation until process exit. A VM thread may already have fetched a
closure address at the time of unregistration. That address continues to
reject calls even if the same image is reloaded under a new generation.
The bridge then aborts the ELF load without calling `JNI_OnUnload`.
Cleanup preserves the original Java exception.

Outstanding initialization borrows, weak-class promotion OOM, in-flight class
reservations, `UnregisterNatives` failure or Guest submit/cleanup failure
permanently quarantine the bridge. Retain possibly reachable registrations,
closures, images and contexts. Return `GW_E_QUARANTINED` and require the
embedder to discard the process. Publication holds module borrows.
CLOSING and quarantine reject new registrations.

This does not replace synchronization of cached entries/background threads or guarantee arbitrary concurrent unload. `python3 android-jni/tests/audit.py` injects production transport/command failures with VM/Guest substitutes, complementing normal device lifecycle tests. See [contexts/ownership](CONTEXTS_AND_OWNERSHIP.md) for thread binding, dynamic capacity, class handoff and dependency attribution.

## JNI capabilities

The bridge implements the JNI 1.6 base table plus GetModule and advertises
at most JNI 10. The Host negotiates this version with the real VM at startup.

Before opening the JNI loader, the Host checks the service ELF note and
passes a fixed version-31 record to the Guest. The record identifies
the JNI bridge sources and exported Core and loader headers, the target ABI,
shared layout sizes, capacity, features, and the negotiated JNI version.
The Guest checks it before reading the runtime session. The same fixed
record carries a ready acknowledgement or the startup error back to the Host.
Deploy the Host and Guest from the same build.

| Artifact | Execution and diagnostics |
| --- | --- |
| Borrowed-carrier SDK | Preserves the Host thread pointer and runs ELF operations on the GNU owner. |
| Adopted SDK | Switches to GNU TLS. Native unwind is enabled explicitly on both sides with `GW_NATIVE_UNWIND_INTEGRATION=1`. |
| Standalone conformance build | Uses the adopted service and enables test signal hooks in its Host. |

The SDK manifest records the selected backend, native unwind, fixture hooks,
and `capabilities.rpc_profile`. Set `GW_RPC_PROFILE=1` to build a matched
diagnostic Host and Guest. The GNU owner prepares a row before carrier
admission. A service binds the row to its own TLS before publishing readiness
and clears the binding before retirement. Diagnostic builds use the measured
request path, so their timings describe that build. The production loader
calls a DSO's JNI lifecycle entrypoints. Tests verify the manifest against
the available snapshot entry and confirm that both domains record calls.

During a borrowed-carrier ELF transaction, the GNU owner checks the writer's
epoch, the physical thread pointer, and the current ticket for every admitted
carrier before refreshing its DTV. The submitting carrier waits on the owner
mailbox while other active carriers are excluded. The image hash identifies
the bytes. The GNU owner audits linked C++ `thread_local` destructor imports
in the image and its dependency closure after provisional `dlopen` and before
`JNI_OnLoad`. An unsupported import or an unreadable ELF table rejects
admission. The check allows the versioned libstdc++ forwarding symbol in its
own image. ELF constructors run on the GNU owner with real GNU TLS. If Guest
code resolves a destructor entry at runtime, the GNU provider must still reject
unsupported registration on a borrowed carrier.

Guest GetVersion returns the negotiated version. GetEnv/AttachCurrentThread reject higher/unknown versions and clear outputs; JNI_OnLoad is checked before commit and rolls back normally on rejection. JRE8 advertises at most JNI1.8; newer hosts at most JNI10. This does not limit Java bytecode versions, but JNI19+ new slots are not provided.

GetModule on pre-JNI9 hosts throws UnsupportedOperationException without reading slot 233. Full ART behavior still needs validation.

A symbol can contain up to 255 bytes. JVM descriptors are stored separately
and can contain up to 65,535 bytes. The method parser accepts up to 255
parameter slots, counting `long` and `double` as two each. The VM counts the
receiver toward this limit for instance methods. A single `RegisterNatives`
batch supports up to 65,535 methods. Native bindings reuse the parsed JNI
layout, and the Guest shares libffi plans across equivalent layouts.

Guest loader lookups report `GW_E_CAPACITY` when a symbol or descriptor
exceeds its limit. Invalid descriptors report `GW_E_ARGUMENT`. JNI reports
capacity violations as `IllegalArgumentException` and allocation failure
as `OutOfMemoryError`, preserving pending exceptions. See
[failure handling](FAILURES.md).

## Configuration and limits

BambooJDK requires the installed image catalog and matching original bytes. It rejects `GW_HOST_VM_ADAPTER` and `GW_HOST_DIRECT_IMAGES`. Android execution policy applies.

A launcher can call `GuestImages.allowPrivateImages(requestRoot, approved)` once before native initialization. Use a fresh app-private session directory and a map of lowercase SHA-256 digests to byte counts from independently approved ARM64 GNU JNI resources. The launcher selects the trusted resources before starting mod code. Never grant approval based on the file being requested.

The installed catalog takes priority. Keep an empty catalog file when no images are bundled. On a miss, the private image must be a regular file under the session root with no symlinks in any path component. The host opens the original file component by component, checks its digest and size again through the descriptor, and passes `/proc/self/fd/N` to the GNU loader. It retains the descriptor until the module closes successfully. It never copies, renames or changes permissions on the file. Loading fails if Android denies access or executable mappings.

The descriptor protects against path replacement. In-place writes to the same inode remain possible. Protect the session directory and files until unload. The GNU loader resolves dependencies outside this approval list. Append verified private dependency directories to `libraryPath` before startup and provide the exact names in `DT_NEEDED`. Do not rely on `$ORIGIN` pointing to the original directory.

See [array caching](ARRAY_COPY_CACHE.md). Domains share agreed POD/addresses/lengths only, not arbitrary ownership of allocators, FILE, pthread, exception objects or JNI references.

Real tests use Android HotSpot. Public JNI does not prove ART compatibility; never pass application ART JNIEnv to a HotSpot bridge. This does not globally intercept bionic dlopen; GNU-internal dlopen uses the Guest loader.
