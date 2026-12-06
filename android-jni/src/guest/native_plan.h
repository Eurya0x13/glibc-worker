#ifndef GW_GUEST_NATIVE_PLAN_H
#define GW_GUEST_NATIVE_PLAN_H
#include <stddef.h>
#include <ffi.h>
#include "jni_signature.h"

/* Both objects stay at the same address for a borrowed ffi_call. */
struct native_plan {
  ffi_cif cif;
  ffi_type *types[GW_JNI_MAX_ARGS + 2];
};

enum { GW_NATIVE_PLAN_CAPACITY = 64 };

struct native_plan_pool {
  struct native_plan *storage;
  size_t stride;
  int (*prepare)(struct native_plan *, const struct gw_jni_plan *);
};

_Static_assert(sizeof(struct native_plan_pool) == 24 &&
                   offsetof(struct native_plan_pool, prepare) == 16,
               "Guest libffi plan pool Zig ABI");

__attribute__((visibility("hidden"))) int gw_guest_native_plan_lookup(
    const struct gw_jni_plan *, struct native_plan *scratch,
    struct native_plan **result, const struct native_plan_pool *);

/* Invoke libffi with its actual platform-specific CIF and ABI definitions. */
static inline int prepare_native_plan(struct native_plan *plan,
                                      const struct gw_jni_plan *layout) {
  plan->types[0] = plan->types[1] = &ffi_type_pointer;
  for (unsigned i = 0; i < layout->count; i++) {
    plan->types[i + 2] = jni_ffi_type(layout->types[i]);
  }

  return ffi_prep_cif(&plan->cif, FFI_DEFAULT_ABI, layout->count + 2,
                      jni_ffi_type(layout->result), plan->types) == FFI_OK
             ? 0
             : 5;
}
#endif
