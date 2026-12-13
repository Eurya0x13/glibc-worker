#ifndef GW_JNI_VM_ADAPTER_H
#define GW_JNI_VM_ADAPTER_H
#include "loader_backend.h"

#define GW_JNI_GUEST_STUBS_V5 5u

#ifndef __ANDROID__
/* Linux adapter fixtures register once before startup. */
#define GW_JNI_VM_ADAPTER_V1 1u
struct gw_jni_vm_adapter_v1 {
  uint32_t abi_version, struct_size;
  int (*install)(JNIEnv *, const char *native_directory,
                 const char *vm_library_path, struct gw_loader_error *);
  int (*restore)(JNIEnv *, struct gw_loader_error *);
};
#endif

/* AArch64 code-generation contract. The 2048 16-byte JNI stubs
 * correspond one-to-one with 8-byte slots. Generated wrappers pass the
 * address of a slot in x17 to dispatch, preserving all JNI arguments.
 * The arrays and dispatch code must outlive all VM-generated wrappers. */
struct gw_jni_guest_stubs_v1 {
  uint32_t version, size;
  const void *stubs;
  const void *slots;
  const void *dispatch;
};

/* ARM64 inline call-in ABI. A JavaThread owns one zeroed carrier.
 * The first word caches the TLS address. The other two describe the innermost
 * active inline call only, never a stack to reuse after leave. Only the
 * carrier thread may access these words. They are not GC roots. */
struct gw_jni_guest_carrier_v3 {
  void *tls;
  uintptr_t guest_sp;
  void *domain;
};

/* For a live integer binding without stack arguments, the VM may spill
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
/* BambooJDK installs all three callbacks before creating a carrier.
 * guest_entries points to immutable GNU functions in JNI table order, with
 * the four reserved slots. It is not a JNIEnv. Both GNU entry points and
 * paired pthreads receive the JavaThread's real environment. The VM checks
 * stack and thread ownership before dispatch. Slot entries take context in
 * x0 and arg5 in x5. Otherwise preserve all JNI arguments, including x0.
 * Clear *active_context before TLS destructors. Unregister with zeros. */
struct gw_jni_route_slot_v1 {
  const void *entry;
  uintptr_t arg5;
};
typedef int (*gw_jni_slot_router_v1)(JNIEnv *, uintptr_t low, uintptr_t high,
                                     const void *guest_entries, size_t slots,
                                     void *const *active_context,
                                     const struct gw_jni_route_slot_v1 *table);
typedef int (*gw_jni_peer_router_v1)(JNIEnv *, uintptr_t low, uintptr_t high,
                                    const void *guest_entries, size_t slots,
                                    uintptr_t peer_tp);
int gw_jni_set_carrier_router_v1(gw_jni_slot_router_v1 slots,
                                 gw_jni_slot_router_v1 arrays,
                                 gw_jni_peer_router_v1 peer);
#ifndef __ANDROID__
int gw_jni_register_vm_adapter(const struct gw_jni_vm_adapter_v1 *);
#endif
/* Only the VM writes the carrier's guest_sp
 * and domain. After a successful enter it saves the old pair, publishes
 * words 1 and 2 of the frame and restores the pair before calling leave.
 * SDK owns bytes [0,576), VM [576,608) of the aligned scratch frame.
 * The tls cache word stays with the carrier across nested calls. */
const struct gw_jni_guest_stubs_v3 *gw_jni_get_guest_stubs_v5(void);
#ifdef __cplusplus
}
#endif
#endif
