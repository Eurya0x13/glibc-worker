#ifndef GW_TYPED_NATIVE_H
#define GW_TYPED_NATIVE_H
#include <string.h>
#include "full_protocol.h"

enum gw_native_shape {
  GW_NATIVE_FFI,

#define GW_TYPED_NATIVE(name, ret, args, type, member, params, values) \
  GW_NATIVE_##name,
#include "typed_native.inc"
#undef GW_TYPED_NATIVE
};

/* types and ret come from a fully validated JNI method descriptor. */
static inline enum gw_native_shape gw_native_shape(int count, const char *types,
                                                   char ret) {
#define GW_TYPED_NATIVE(name, kind, args, type, member, params, values) \
  if (ret == kind && count == (int)(sizeof(args) - 1) &&                \
      !memcmp(types, args, sizeof(args) - 1)) {                         \
    return GW_NATIVE_##name;                                            \
  }
#include "typed_native.inc"
#undef GW_TYPED_NATIVE
  return GW_NATIVE_FFI;
}

static inline int gw_invoke_typed_native(struct fb_call *call, JNIEnv *env) {
  const jvalue *a = call->args;
  switch (call->native_shape) {
#define GW_TYPED_NATIVE(name, ret, args, type, member, params, values) \
  case GW_NATIVE_##name: {                                             \
    typedef type(JNICALL * entry) params;                              \
    call->result.member = ((entry)call->function)values;               \
    return 1;                                                          \
  }
#include "typed_native.inc"
#undef GW_TYPED_NATIVE
    default:
      return 0;
  }
}
#endif
