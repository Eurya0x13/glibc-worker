#ifndef GW_DIRECT_CALLOUT_H
#define GW_DIRECT_CALLOUT_H

#include <jni.h>
#include <stddef.h>
#include <stdint.h>
#include "domain_context.h"

/* Direct same-carrier reverse-JNI table for borrowed carriers.
 * Host populates this once at startup; Guest invokes co->callout (in Host)
 * which restores Host sp and x18 and invokes the typed Host helper directly
 * without packing fb_rpc or running domain_swap. */
struct fb_rpc;
struct jni_domain_context;

struct gw_host_callout_table {
  const void *callout;
  void (*generic_rpc)(void *c, struct fb_rpc *frame);
  jint (*GetVersion)(void *c);
  jboolean (*ExceptionCheck)(void *c);
  void (*ExceptionClear)(void *c);
  jboolean (*IsSameObject)(void *c, jobject a, jobject b);
  jsize (*GetArrayLength)(void *c, jarray array);
  void *(*GetDirectBufferAddress)(void *c, jobject buf);
  jlong (*GetDirectBufferCapacity)(void *c, jobject buf);
  void *(*GetPrimitiveArrayCritical)(void *c, jarray array, jboolean *isCopy);
  void (*ReleasePrimitiveArrayCritical)(void *c, jarray array, void *carray,
                                        jint mode);
  void (*GetByteArrayRegion)(void *c, jbyteArray array, jsize start, jsize len,
                             jbyte *buf);
  void (*SetByteArrayRegion)(void *c, jbyteArray array, jsize start, jsize len,
                             const jbyte *buf);
  jbyte *(*GetByteArrayElements)(void *c, jbyteArray array, jboolean *isCopy);
  void (*ReleaseByteArrayElements)(void *c, jbyteArray array, jbyte *elems,
                                   jint mode);
  jboolean (*GetBooleanField)(void *c, jobject obj, jfieldID fid);
  jbyte (*GetByteField)(void *c, jobject obj, jfieldID fid);
  jchar (*GetCharField)(void *c, jobject obj, jfieldID fid);
  jshort (*GetShortField)(void *c, jobject obj, jfieldID fid);
  jint (*GetIntField)(void *c, jobject obj, jfieldID fid);
  jlong (*GetLongField)(void *c, jobject obj, jfieldID fid);
  jfloat (*GetFloatField)(void *c, jobject obj, jfieldID fid);
  jdouble (*GetDoubleField)(void *c, jobject obj, jfieldID fid);
  jobject (*GetObjectField)(void *c, jobject obj, jfieldID fid);
  void (*SetBooleanField)(void *c, jobject obj, jfieldID fid, jboolean val);
  void (*SetByteField)(void *c, jobject obj, jfieldID fid, jbyte val);
  void (*SetCharField)(void *c, jobject obj, jfieldID fid, jchar val);
  void (*SetShortField)(void *c, jobject obj, jfieldID fid, jshort val);
  void (*SetIntField)(void *c, jobject obj, jfieldID fid, jint val);
  void (*SetLongField)(void *c, jobject obj, jfieldID fid, jlong val);
  void (*SetFloatField)(void *c, jobject obj, jfieldID fid, jfloat val);
  void (*SetDoubleField)(void *c, jobject obj, jfieldID fid, jdouble val);
  void (*SetObjectField)(void *c, jobject obj, jfieldID fid, jobject val);
  void (*DeleteLocalRef)(void *c, jobject ref);
  jobject (*NewLocalRef)(void *c, jobject ref);
  jint (*PushLocalFrame)(void *c, jint capacity);
  jobject (*PopLocalFrame)(void *c, jobject result);
  jclass (*GetObjectClass)(void *c, jobject obj);
  jint (*CallIntMethodA)(void *c, jobject obj, jmethodID method,
                         const jvalue *args, uint64_t module);
  jvalue (*invoke)(void *c, uint64_t module, int api, const jvalue *args);
};

_Static_assert(offsetof(struct domain, sp) == 0 &&
                   offsetof(struct domain, saved[12]) == 120 &&
                   offsetof(struct domain, saved[21]) == 192 &&
                   offsetof(struct domain, saved[28]) == 248 &&
                   sizeof(struct domain) == 256,
               "Direct callout/callin domain assembly offsets");

#pragma GCC visibility push(hidden)
extern const struct gw_host_callout_table gw_host_callout_table;
#if defined(__ANDROID__) && defined(__aarch64__)
extern const char gw_host_vm_callout[];
#endif

/* Assembly trampoline in host/direct_callout.S:
 * x0/rdi = ctx, x1..x4/rsi..r8 = up to 4 int/ptr args, x5/r9 = host_fn,
 * v0..v7/xmm0..xmm7 = fp args untouched; host_ctx loaded from [ctx + 248]. */
uintptr_t gw_host_callout(struct jni_domain_context *ctx, uintptr_t a1,
                          uintptr_t a2, uintptr_t a3, uintptr_t a4,
                          const void *host_fn);
#pragma GCC visibility pop

typedef uintptr_t (*gw_callout_fn)(struct jni_domain_context *ctx, uintptr_t a1,
                                   uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                   const void *host_fn);
typedef jvalue (*gw_invoke_fn)(struct jni_domain_context *, uint64_t, int,
                               const jvalue *, uintptr_t, const void *);
typedef jfloat (*gw_callout_f_fn)(struct jni_domain_context *ctx, uintptr_t a1,
                                  uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                  const void *host_fn);
typedef jdouble (*gw_callout_d_fn)(struct jni_domain_context *ctx, uintptr_t a1,
                                   uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                   const void *host_fn);
typedef void (*gw_callout_setf_fn)(struct jni_domain_context *ctx, uintptr_t a1,
                                   uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                   const void *host_fn, jfloat val);
typedef void (*gw_callout_setd_fn)(struct jni_domain_context *ctx, uintptr_t a1,
                                   uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                   const void *host_fn, jdouble val);

static inline uintptr_t gw_call_host(const struct gw_host_callout_table *co,
                                     struct jni_domain_context *ctx,
                                     uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                     uintptr_t a4, const void *host_fn) {
  return ((gw_callout_fn)co->callout)(ctx, a1, a2, a3, a4, host_fn);
}

static inline jfloat gw_call_host_f(const struct gw_host_callout_table *co,
                                    struct jni_domain_context *ctx,
                                    uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                    uintptr_t a4, const void *host_fn) {
  return ((gw_callout_f_fn)co->callout)(ctx, a1, a2, a3, a4, host_fn);
}

static inline jdouble gw_call_host_d(const struct gw_host_callout_table *co,
                                     struct jni_domain_context *ctx,
                                     uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                     uintptr_t a4, const void *host_fn) {
  return ((gw_callout_d_fn)co->callout)(ctx, a1, a2, a3, a4, host_fn);
}

static inline void gw_call_host_setf(const struct gw_host_callout_table *co,
                                     struct jni_domain_context *ctx,
                                     uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                     uintptr_t a4, const void *host_fn,
                                     jfloat val) {
  ((gw_callout_setf_fn)co->callout)(ctx, a1, a2, a3, a4, host_fn, val);
}

static inline void gw_call_host_setd(const struct gw_host_callout_table *co,
                                     struct jni_domain_context *ctx,
                                     uintptr_t a1, uintptr_t a2, uintptr_t a3,
                                     uintptr_t a4, const void *host_fn,
                                     jdouble val) {
  ((gw_callout_setd_fn)co->callout)(ctx, a1, a2, a3, a4, host_fn, val);
}

#endif
