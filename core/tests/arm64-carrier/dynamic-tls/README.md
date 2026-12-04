# ARM64 dynamic TLS with pre-admitted bionic carriers

Build the matching GNU loader and libc with `--advanced-carriers` or
`--carrier-compat`. The [borrowed runtime builder](../../../scripts/build-borrowed-runtime.py)
applies the [dynamic TLS patches](../../../scripts/borrowed_runtime/dynamic_tls.py)
after the static TLSDESC patch.

## What runs where

- The initial GNU loader records its TP and Linux TID immediately after installing its initial TCB in `init_tls`. `__gw_trial_tls_owner()` verifies both identities without accessing a purported GNU TCB on an unknown thread.
- The GNU owner opens and pins the module, obtains `size_t modid` with GNU `dlinfo(handle, RTLD_DI_TLS_MODID, &modid)` and freezes **all** borrowed accesses, including nesting, retained pointers and signal callbacks.
- While frozen, the owner calls `int __gw_trial_tls_prepare(uintptr_t physical_tp, size_t modid)` for each registered carrier and each reachable TLS module. It refreshes the target's actual GNU DTV using the existing slotinfo and resize code, then uses the GNU loader's normal block allocation and initialization for that target. The executing GNU owner keeps its own hardware TP. GNU allocation/free can take locks. The GNU allocation routines retain their normal fatal OOM behavior.
- Publish completion across the same Host gate. The owner or the carrier can check `int __gw_trial_tls_check(uintptr_t physical_tp, size_t modid)` before admitting a call. Results are 0 for a populated block at the current generation, ESRCH for an unknown physical TP, ENOENT for an unknown/retired module ID, or EAGAIN for an unprepared/stale slot. Attempts by a foreign or registered carrier thread to call prepare return EPERM before loader lock or allocator access. The caller must hold a valid module handle; numeric IDs can be reused.
- In the read epoch, real `_dl_tlsdesc_dynamic` uses the logical DTV, the actual generation, the module ID/capacity and the target entry. Its returned offset is relative to the *physical* TP. Real GNU `__tls_get_addr` handles the conventional TLS index ABI and returns an absolute address into exactly the same block. Native GNU owner accesses retain glibc's normal lazy path. The existing handling of undefined weak TLS and the original static TLSDESC treatment stay independent.
- A transaction that changes the loader generation invalidates admission until preparation/check has succeeded again. Before `dlclose`, suspend new entries and wait for **every** prior user of the module, its TLS addresses, pending handlers and destructors. The loader's own TLS lock serializes its bookkeeping but cannot quiesce callers. Reaping only occurs after the lifetime protocol establishes quiescence. All slot data is in the ordinary GNU DTV, with a normal `to_free` pointer.

The ABI has no recoverable error result for a compiled TLS expression. The recoverable check belongs before calling third-party code. In this disposable prototype, an unprepared call that bypasses the gate triggers an explicit loader fatal diagnostic instead of entering the GNU allocator on a bionic thread or fabricating a pointer. A production embedding that cannot maintain this invariant must decline that workload at admission. Arbitrary concurrent Guest loader calls, first-touch allocation in an async signal handler, stale pointer revocation, carrier-side dlerror/dlinfo, interposed allocators that enter Host, IE/LE, and unregistered thread execution are outside the contract. An RTLD_NOW relocation alone does not preallocate every thread's dynamic TLS.

## Local regression

```bash
core/tests/arm64-carrier/dynamic-tls/test-qemu.sh "$OBJ"
```

`OBJ` is the ARM64 glibc object directory produced by the builder. The QEMU
control uses one real GNU owner, two simulated TP bases and an unregistered
third base. It checks TLSDESC, general-dynamic and local-dynamic TLS, DTV
growth, reused module IDs, preservation of live TLS across generation
changes and fresh data on reopen. Two negative processes check unprepared
TLSDESC and conventional TLS access. [Android companion test](../carrier-lifecycle/README.zh.md)
