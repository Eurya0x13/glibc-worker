#ifndef GW_JNI_BOOTSTRAP_WIRE_H
#define GW_JNI_BOOTSTRAP_WIRE_H
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

#define GW_JNI_BOOTSTRAP_MAGIC UINT64_C(0x47574a4e49424f54)
#define GW_JNI_BOOTSTRAP_VERSION 31u
#define GW_JNI_ARCH_AARCH64 1u
#define GW_JNI_ARCH_X86_64 2u
#define GW_JNI_BOOT_PROFILE 1u
#define GW_JNI_BOOT_WAKE_FILTER 2u
#define GW_JNI_BOOT_NATIVE_UNWIND 4u

enum gw_jni_service_kind {
  GW_JNI_SERVICE_ADOPTED = 1,
  GW_JNI_SERVICE_BORROWED,
  GW_JNI_SERVICE_NATIVE_UNWIND
};

/* Keep this record independent of the session, JNI and libc types. The ELF
   note rejects a different protocol before the service receives this address.
 */
struct gw_jni_wire_layout {
  uint32_t architecture, features;
  uint32_t session, bridge_offset, context, exchange, bridge, carrier, rpc,
      call;
  uint32_t contexts, frames, modules, page_items;
  uint32_t siginfo, ucontext, sigmask, mcontext;
};

struct gw_jni_bootstrap {
  uint64_t magic;
  uint32_t version, size;
  uint8_t identity[32];
  struct gw_jni_wire_layout layout;
  uint32_t jni_version, reserved;
  uint64_t required, session_address;
  _Atomic int complete;
  int error;
  uint64_t accepted;
};

_Static_assert(sizeof(struct gw_jni_bootstrap) == 160 &&
                   offsetof(struct gw_jni_bootstrap, layout) == 48 &&
                   offsetof(struct gw_jni_bootstrap, complete) == 144 &&
                   offsetof(struct gw_jni_bootstrap, accepted) == 152 &&
                   ATOMIC_INT_LOCK_FREE == 2,
               "fixed JNI startup wire record");

#pragma GCC visibility push(hidden)
uint64_t gw_jni_boot_capabilities(unsigned);
int gw_jni_boot_validate(const struct gw_jni_bootstrap *,
                         const struct gw_jni_wire_layout *,
                         const uint8_t (*)[32], uint64_t);
void gw_jni_boot_complete(struct gw_jni_bootstrap *, int, uint64_t);
int gw_jni_boot_status(const struct gw_jni_bootstrap *);
#pragma GCC visibility pop
#endif
