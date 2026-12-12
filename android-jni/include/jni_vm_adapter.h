#ifndef GW_JNI_VM_ADAPTER_H
#define GW_JNI_VM_ADAPTER_H
#include "loader_backend.h"

#define GW_JNI_VM_ADAPTER_V1 1u
#define GW_JNI_GUEST_STUBS_V3 3u
#define GW_JNI_GUEST_STUBS_V5 5u

/* Optional VM-specific integration. Register before gw_host_runtime_start; the
 * table must remain alive until process exit. Public JNI needs no adapter. */
struct gw_jni_vm_adapter_v1 {
  uint32_t abi_version, struct_size;
  int (*install)(JNIEnv *, const char *native_directory,
                 const char *vm_library_path, struct gw_loader_error *);
  int (*restore)(JNIEnv *, struct gw_loader_error *);
};

/* Optional AArch64 code-generation contract. The 2048 16-byte JNI stubs
 * correspond one-to-one with 8-byte slots. Generated wrappers pass the
 * address of a slot in x17 to dispatch, preserving all JNI arguments.
 * The arrays and dispatch code must outlive all VM-generated wrappers. */
struct gw_jni_guest_stubs_v1 {
  uint32_t version, size;
  const void *stubs;
  const void *slots;
  const void *dispatch;
};

/* Optional ARM64 inline call-in ABI. A JavaThread owns one zeroed carrier.
 * The first word is the v2 cache. The other two describe the innermost
 * active inline call only, never a stack to reuse after leave. Only the
 * carrier thread may access these words. They are not GC roots. */
struct gw_jni_guest_carrier_v3 {
  void *tls;
  uintptr_t guest_sp;
  void *domain;
};

/* With version=3, dispatch remains a v2 fallback. For a live untagged
 * non-FP binding with no stack arguments the VM may spill the live
 * arguments from x1..x7 into xregs[1..7] and
 * pass a 16-byte-aligned 608-byte scratch frame to enter. On success its
 * first three words are Guest JNIEnv*, aligned sp and domain. Call leave
 * exactly once after restoring the Host stack, x18, FPCR and FPSR.
 * A NULL result from enter means return zero without calling leave.
 * The VM owns the native invocation's local reference scope. It must
 * preserve it through nested callbacks and reclaim it on native return. */
struct gw_jni_guest_stubs_v3 {
  struct gw_jni_guest_stubs_v1 base;
  void *(*enter)(void *binding, JNIEnv *, uint64_t *xregs, void *frame,
                 struct gw_jni_guest_carrier_v3 *);
  uint64_t (*leave)(void *binding, void *frame, uint64_t result);
};

#ifdef __cplusplus
extern "C" {
#endif
/* Register before startup. The VM installs a route on the calling JavaThread
 * for [low, high) and withdraws it on an all-zero payload. Slot count includes
 * reserved entries. The callback and cached entry points must outlive the VM.
 * The private environment is only valid until withdrawal or thread exit. */
typedef int (*gw_jni_env_router_v1)(JNIEnv *, uintptr_t low, uintptr_t high,
                                    JNIEnv *private_env, size_t slots);
int gw_jni_set_env_router_v1(gw_jni_env_router_v1);
/* Optional V1 extension for ARM64 borrowed carriers with native handles.
 * The SDK supplies one immutable descriptor per JNI table slot, including
 * the reserved entries. Only non-NULL targets may be called. The VM checks
 * the current JNIEnv, owner TP and Guest stack before reading *active_context
 * on each call. With a non-NULL context and target, tail-call entry with
 * x0 = context, x5 = arg5, preserving x1..x4, v0..v7 and LR. Otherwise use
 * the original V1 route with all argument registers intact.
 *
 * Only the owning carrier accesses active_context. It clears the value
 * before GNU TLS teardown. Its storage lasts until withdrawal or thread
 * exit. Withdraw with all payload words zero. The VM also offers V1. */
struct gw_jni_route_slot_v1 {
  const void *entry;
  uintptr_t arg5;
};
typedef int (*gw_jni_slot_router_v1)(JNIEnv *, uintptr_t low, uintptr_t high,
                                     JNIEnv *private_env, size_t slots,
                                     void *const *active_context,
                                     const struct gw_jni_route_slot_v1 *table);
int gw_jni_set_slot_router_v1(gw_jni_slot_router_v1);
/* Optional companion to the V1 slot router. A VM offering this route owns
 * Get/Release<Type>ArrayElements storage, including large copies. It must
 * accept releases on other attached threads after route withdrawal. The
 * SDK selects it only for a cache-enabled borrowed VM-handle runtime. */
int gw_jni_set_array_router_v1(gw_jni_slot_router_v1);
/* Optional independent GNU pthread route. The attached VM helper installs
 * the peer's stack interval and TLS identity before returning its JNIEnv,
 * and withdraws the route with zero arguments before detaching. */
typedef int (*gw_jni_peer_router_v1)(JNIEnv *, uintptr_t low, uintptr_t high,
                                    JNIEnv *private_env, size_t slots,
                                    uintptr_t peer_tp);
int gw_jni_set_peer_router_v1(gw_jni_peer_router_v1);
/* Freezes one adapter per process: GW_OK only before the first bridge start;
   a later registration of a different table is refused. */
int gw_jni_register_vm_adapter(const struct gw_jni_vm_adapter_v1 *);
/* NULL on targets and configurations without the register fast path. */
const struct gw_jni_guest_stubs_v1 *gw_jni_get_guest_stubs_v1(void);

/* Same layout, version 2. In addition to x17, the compiled wrapper passes
 * x15 = &cache, a zero-initialized void * owned by the current JavaThread.
 * It follows the native carrier (never a virtual thread), is accessed only
 * by that pthread, and must be discarded when the JavaThread detaches.
 * The bridge itself remains mapped for the life of the VM. */
const struct gw_jni_guest_stubs_v1 *gw_jni_get_guest_stubs_v2(void);
const struct gw_jni_guest_stubs_v3 *gw_jni_get_guest_stubs_v3(void);
/* V5 reuses V3's table layout. Only the VM writes the carrier's guest_sp
 * and domain. After a successful enter it saves the old pair, publishes
 * words 1 and 2 of the frame and restores the pair before calling leave.
 * SDK owns bytes [0,576), VM [576,608) of the aligned scratch frame.
 * The tls cache word stays with the carrier across nested calls. */
const struct gw_jni_guest_stubs_v3 *gw_jni_get_guest_stubs_v5(void);
#ifdef __cplusplus
}
#endif
#endif
