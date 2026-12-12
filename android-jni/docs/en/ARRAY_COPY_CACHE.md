# Primitive array copy cache

[English](../en/ARRAY_COPY_CACHE.md) | [简体中文](../zh/ARRAY_COPY_CACHE.md)

The VM or the SDK owns copies returned by JNI Get/ReleasePrimitiveTypeArrayElements.
Only one pool implementation is active for a runtime.

## VM-owned copies

On borrowed ARM64 threads using VM handles, a VM can offer
`gw_jni_set_array_router_v1` alongside `gw_jni_set_slot_router_v1`.
The SDK accepts this route when the selected JNI provider is `libjvm.so`,
slot routing is active and the cache is enabled. The 16 Elements entries
then use the live VM table, including JVMTI replacements and CheckJNI.
HotSpot knows the array length inside the original JNI entry. This avoids
extra calls to GetArrayLength and the Region APIs while preserving the
copy, release modes and empty-array behavior. Critical access is unchanged.

The log shows `ARRAY_COPY_OWNER vm=1` followed by `ARRAY_COPY_CACHE enabled=0`.
The latter and the finish counters describe the disabled SDK pools only.
The VM must accept final release from another attached thread even after
the original carrier exits. The SDK retains no array pointers on this path.
Use the borrowed fixture's `--boundary-cost handles` to check lifetimes
and `--boundary-cost elements` to measure different sizes.

BambooJDK selects a pool by the number of bytes in the primitive array.
It provides 16 slots for copies up to 1 KiB and 16 separate slots for copies
over 1 KiB through 16 KiB. The two pools never evict each other. Copies
from 1 MiB through 8 MiB use up to eight buffers with a combined 32 MiB
budget. If no slot is available or the size falls between pools, HotSpot
uses its usual allocation path. An empty array keeps the VM's usual
empty-array result. A commit keeps the buffer leased until final release.

## SDK fallback

When the VM route is unavailable, `src/host/array_copy.zig` manages the
bounded Host cache. The C ABI check verifies slots against the Host header.

The large buffer cache accepts arrays totaling 1 MiB through 8 MiB, inclusive. At most eight slots and 32 MiB of data capacity are allocated on demand; this excludes malloc metadata, JVM heap and fallback VM copies. Arrays outside both policies, slot or budget exhaustion and allocation failure use the original VM Elements path.

On Android, startup checks which library provides `GetByteArrayElements` in the selected JNI table. If it resolves to `libart.so` or `libartd.so`, ART handles every size and decides when a copy is necessary. HotSpot and unidentified providers enable the large buffer cache by default. This works when both VMs share a process.

When the provider is `libjvm.so`, a separate pool serves `byte[]` of 1 through 1024 bytes. It reserves 16 static buffers of 1024 bytes each, plus metadata and alignment. Empty arrays and other primitive types skip this pool. Atomic reservation holds each slot through final release. Exhaustion falls back to the VM without consuming or evicting large buffers. The startup log shows `small_bytes=1` when enabled. The `active` count includes both pools. Only large buffers contribute to `hits`, `misses`, `fallback` and `retained_bytes`.

`GW_HOST_ARRAY_COPY_CACHE` forces the large buffer policy. `GW_HOST_DISABLE_ARRAY_COPY_CACHE` forces the VM Elements path and takes precedence when both flags are set.

Buffers remain actively allocated. Android allocators may retain virtual addresses after free while returning physical pages; rewriting later temporary copies causes minor faults. Reusing live allocations avoids repeated free/page-touch without changing process allocator policy or locking physical pages. First use still allocates/touches memory and JNI content copying remains.

One MiB is 1,048,576 bytes. Thresholds use bytes, not element count: 262,144 int elements reach the lower bound. Slot and byte limits are independent; small qualifying arrays occupying all slots can force fallback.

## Ownership and release

Host takes a static or dynamically allocated buffer, fills it via the VM GetArrayRegion and reports isCopy=JNI_TRUE. Return buffers only through matching Release; Guest must not free them.

| Mode | Behavior |
| --- | --- |
| 0 | Copy back and return slot |
| JNI_ABORT | Return slot without copy-back |
| JNI_COMMIT | Copy back while retaining the same copy; final release remains required |

All eight primitive types are covered. Active pointer/type identify ownership, supporting valid cross-call/cross-thread release. The cache holds no JNIEnv, ClassLoader or JNI object references; callers keep array references valid. No VM call occurs under the cache lock. Release skips the lock when there are no outstanding cache leases. Synchronize pointer handoffs between threads.

Copy-back preserves an existing pending exception's identity. Shutdown frees dynamically allocated idle capacity after Host helpers quiesce; outstanding active copies are retained with diagnostics rather than freed into dangling pointers. Normal exit requires `active=0 retained_bytes=0`.

## Use and validation

Select the policy in `gw_host_bridge_config.flags`. Test-app `--array-copy-cache auto|on|off` options are fixture inputs, not production runtime flags.

`tests/native/array_copy_checks.c` and `tests/java/benchmark/PayloadModule.java` run under jvm-jni's real VM host: eight types, COMMIT lifetime, release modes, exception identity, GC, concurrent borrows, cross-thread return and capacity fallback. See the [integration manual](../../../jvm-jni/tests/README.md).

The cache reduces repeated allocation/page-touch, not actual copying. Thresholds do not guarantee equal benefit on every VM/workload. Pin JRE, APK, cache state and workload; compare latency, faults, retained capacity and full save/exit. Microbenchmark percentages are not game/mod gains.

From the workspace root, `python3 android-jni/tests/array_cache.py` links
the ReleaseSafe Zig pool with the ASan/UBSan mock JNI fixture. It covers
COMMIT lifetime, exceptions, slot and byte limits, cross-thread return,
and cleanup with an outstanding lease. `tests/native/allocator_pages.c`
independently probes Android allocator page return. It temporarily changes
its own M_DECAY_TIME, compares repeated allocations with retained buffers,
and uses mincore for residency. Never link it into products or change app
allocator policy through it.

## Source mechanisms

Android 13 Scudo [`MapAllocatorCache::store`](https://android.googlesource.com/platform/external/scudo/+/8e2d762272cd7bed1362cbe22016d1d9754d74f8/standalone/secondary.h) can return physical pages while retaining mappings in immediate-release mode; ineligible allocations are unmapped. [`M_DECAY_TIME`](https://android.googlesource.com/platform/external/scudo/+/8e2d762272cd7bed1362cbe22016d1d9754d74f8/standalone/wrappers_c.inc) selects an allowed release interval. These explain possible mechanisms, not uniform behavior across Android vendors/processes/sizes.

[OpenJDK17 JNI Elements](https://github.com/openjdk/jdk17u/blob/jdk-17.0.14-ga/src/hotspot/share/prims/jni.cpp#L2235) allocates/fills primitive-array copies and frees on final release. Retaining live allocations reduces repeated faults. Virtual address reuse does not prove physical residency; total array time is not bridge scheduling cost.
