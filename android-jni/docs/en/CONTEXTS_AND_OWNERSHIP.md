# Contexts, reentry and registration ownership

[English](../en/CONTEXTS_AND_OWNERSHIP.md) | [简体中文](../zh/CONTEXTS_AND_OWNERSHIP.md)

This contract defines JNI thread identity, shared call frames and native-registration lifetime. See [execution scopes](../../../bionic-dlopen/docs/en/EXECUTION_SCOPES.md) for loader borrows and [failure handling](FAILURES.md) for unrecoverable errors.

## Thread binding and capacity

A Host thread's first bridge entry binds a private context and an adopted Guest domain until thread exit. Guest-created threads bind a context and Host JNI helper through AttachCurrentThread; the controller reclaims them after DetachCurrentThread. Contexts preserve JNI/TLS identity rather than transferring to unrelated threads after each call. Guest DetachCurrentThread cannot detach Host-origin threads.

`GW_CONTEXTS` is initial inline capacity, default 16 and build range 2..256, including owner context. Host callers and Guest attachments share one dynamic directory. Exhaustion grows by 16; both sides CAS-claim a FREE slot without waiting for older threads to release slots. Safe exit/detach/startup failure permits slot reuse while retaining capacity.

A Guest pthread keeps its GNU TID and TLS. The Host helper attaches to the
VM with a distinct TID, Java Thread identity, and real JNIEnv. The helper
services reverse JNI with sequenced notifications while the Guest pthread
can pump nested calls on its own stack. Attachment and detachment wait
for the helper's acknowledgement. A Host-origin carrier uses the direct
path for ordinary reverse JNI.

The Zig ELF executor distinguishes the GNU owner, a carrier, and a Guest
pthread. The owner runs bridge-mediated image loads, closes, symbol
lookups, and code-origin queries. Requests from the other two origins
queue behind the ELF mutex and wait for a futex acknowledgement. Native
`JNI_OnLoad` and `JNI_OnUnload` run on the designated JNI context after or
before the corresponding ELF operation.

Ordinary frames start at 12 depths per context and grow by 16. Host commands and Guest JNI RPC use stable frame addresses; existing request/response, arguments and results never move. Twelve is not an execution limit. VM/native stacks, memory and signed-index overflow checks still bound recursion.

Growth failure preserves an exception or raises OutOfMemoryError at Host entry; Guest attach clears JNIEnv and returns JNI_ENOMEM. An independent emergency RPC can report failure, query/clear exceptions and perform required releases without allocating another frame. It does not bypass thread identity. Integer boundaries reject as exhaustion before signed overflow.

## Storage and publication

A four-level radix directory has 256 branches per level and contiguous 16-entry leaf pages. Initial entries are inline; the allocating libc uses mmap for extensions. Atomic release/acquire publishes directories/pages. Losing allocators munmap only unpublished candidates. Published pages never move/reclaim before process exit, preventing cross-domain dangling addresses.

Shared pages contain POD, atomic sequences and stable addresses only. The
attach name and thread group are borrowed until the helper acknowledges
the request. A routed JNIEnv exposes the public JNI table to the registered
Guest thread until detach. Private thread records, pthread and allocator
state remain domain-owned. Per-context reference indexes use Zig dynamic
vectors. Growing indexes never moves published reference slots.

When VM handles are active, borrowed Java threads use the VM's JNI handles
and local frames. In token mode, an admitted borrowed carrier owns the
local tokens for its native entry.
The Zig ledger stores incoming references and callback results inline
and grows overflow storage on the same carrier. An inner VM local frame
can retire its tokens while preserving the outer entry's references.
Retired tokens cannot match a later entry or a different carrier.

Reverse JNI resolves carrier-local arguments before using the shared
reference table. It acquires the shared reference lock only if an argument
uses that table. Global references, weak references, and interned IDs still
use shared storage. Entries with no private frame and failed private
reservations use the shared fallback.

Initial capacity is not a budget: bindings also need stacks, VM attachment and private state, subject to OS/VM limits. Reuse does not reset event epochs or discard frame directories. Shutdown/quarantine does not authorize revoking arbitrary work.

A Host-origin context moves from reserved to running after adoption succeeds. Carrier teardown releases the domain before publishing the slot as free. Guest-origin attachments use the Host controller and keep their attachment until both sides have finished.

## Class registration and handoff

One logical module owns a Java class's bridged native registration at a time. Weak class references do not extend ClassLoader lifetime.

The Host snapshots the method table for each nonempty `RegisterNatives`
call. One synchronous request to the GNU loader owner resolves every
address individually. The Host checks ownership and acquires the required
provider scopes before replacing addresses in its private copy with the
corresponding trampolines. Independent JNI calls stay in program order.

1. RegisterNatives reserves the class and holds module scope before publishing. Concurrent updates to a class with registration/unregistration in flight explicitly fail.
2. Preparation failure before VM entry withdraws new unpublished records/trampolines. VM RegisterNatives may partially publish even on failure; retain ownership/trampolines until safe unregister/unload.
3. Explicit UnregisterNatives of an owned class requires the same current module; without a current module, borrow its recorded owner. Reserve even unowned-class unregister to prevent racing new registration.
4. Successful VM unregister without pending exception removes class ownership, allowing handoff. Release only the class record; old module trampolines stay until module unload to protect other classes/in-flight calls.
5. Synchronous `JNI_OnUnload` may unregister a class recorded against its
   closing module. This permission ends with the hook. The final unbind
   handles remaining classes owned by that same module.
6. Uncertain unregister of an owned class permanently quarantines, retaining records/trampolines/images for embedder process disposal; no automatic kill/recovery.

The Zig registry tracks live registrations and indexes them by module.
Explicit unregister and automatic retirement claim the same removal state.
VM reference promotion and unregistration run after releasing the registry
lock. The claim protects the weak reference until the VM result is known.
Callers still synchronize method execution and any cached entries with
unload.

Method and field lookups reuse an interned ID once the requesting class
matches its weak declaring class. A miss can require reflection to find
the actual declaring class. Descriptor parsing and weak-reference creation
run outside the shared handle lock, followed by a publication check.
The field cache preserves its per-carrier invalidation rules.

These rules follow class-level [JNI registration/relinking](https://docs.oracle.com/en/java/javase/26/docs/specs/jni/functions.html#registering-native-methods), not arbitrary per-method multiple ownership.

## Dependency function ownership

The current module owns the registration. The matched GNU loader separately
identifies the actual executable mapping and its generation. A binding
records that generation and the applicable retention rule. This also applies
to entries returned by symbol lookup.

The Guest registry associates each bridge generation with the GNU
`link_map` and its serial. If a mapping address is recycled, its serial
must still match to identify a managed provider. A failed `dlclose`
retains the mapping record and closes admission for that generation.

- For the owner image and its normal ELF dependency closure, the owner's
  execution scope keeps the code mapped. The proof uses glibc's dependency
  list under the loader lock and includes hidden function addresses.
- An independently loaded, managed provider has its own generation. The
  bridge holds both scopes when publishing and when calling the entry. If the
  provider closes or reloads, the old binding rejects new calls.
- An independently opened Guest DSO outside the managed loader has no such
  lease. The bridge rejects its entry. The module remains responsible for
  direct calls and for closing its own handles.

On a Guest attachment with no current module, all addresses must identify
one managed provider before the bridge can assign registration ownership.
An unknown or mixed batch is rejected before any VM entry is published.

Each load owns a JNI frame and the provisional admission for its image.
Reentry from `JNI_OnLoad` can complete a separate load on the same carrier.
If the outer load fails, rollback closes its own admission and withdraws
its registrations before releasing the image. The first pending Java
exception survives any secondary rollback exception.

During a registration batch, Zig owns the scope for the registration
owner and each independently managed provider. If a provider is already
retiring, publication stops and the batch returns the acquired scopes in
reverse order.

The retirement scheduler serializes queue admission and startup of the
unload daemon. The daemon joins the Host VM for deferred close and detaches
before the loader returns from shutdown. A failure to start or join it
quarantines the bridge.

An unload transaction restores the enclosing hook state before unbinding
VM methods or closing the image. When the hook throws, cleanup keeps the
first exception alive and restores it before retiring the JNI frame.

## Validation entrypoints

- `python3 android-jni/tests/context_pages.py`: ASan/UBSan concurrent claims, stable addresses, 96-depth frames, page allocation failure/recovery.
- Add `--baseline-ref COMMIT`: same fixture/C -O1, capacities 16/256/1024/4096, one warmup and ten balanced paired measurements per capacity with fresh processes. `--android-ndk PATH --ffi-include PATH --device SERIAL` runs standalone bionic under shell UID and records thermal state. These are batch-average owner-pump CPU costs, not full TLS/JNI/RPC latency or game gains.
- failures.py covers production RPC allocation/emergency/private/TLS/adoption failures with substitutes; bindings.py/resources.py cover real libffi, class handoff/reentry rejection, quarantine, Zig owner growth/OOM.
- Android coverage runs three rounds of 32 Host/32 Guest threads, 32-level reentry, shared-dependency registration, background top-level reverse attribution, ambiguous/mixed rejection and post-unload ownership, alongside scope/mutex/JNI/rollback/final-zero-resource checks.

These do not establish full ART/JNI, arbitrary background work, user-lock/pin-cycle safety, deadlines or safe cancellation; see the lifecycle contract.
