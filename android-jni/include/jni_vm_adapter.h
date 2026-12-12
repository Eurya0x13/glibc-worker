#ifndef GW_JNI_VM_ADAPTER_H
#define GW_JNI_VM_ADAPTER_H
#include "loader_backend.h"

#define GW_JNI_VM_ADAPTER_V1 1u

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

#ifdef __cplusplus
extern "C" {
#endif
/* Freezes one adapter per process: GW_OK only before the first bridge start;
   a later registration of a different table is refused. */
int gw_jni_register_vm_adapter(const struct gw_jni_vm_adapter_v1 *);
/* NULL on targets and configurations without the register fast path. */
const struct gw_jni_guest_stubs_v1 *gw_jni_get_guest_stubs_v1(void);
#ifdef __cplusplus
}
#endif
#endif
