#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include "host_internal.h"
#include "array_copy_abi.h"
#include "direct_handoff.h"
#include "direct_callout.h"
#include "jni_vm_adapter.h"
#ifdef GW_DOMAIN_NONLOCAL
#include "domain_runtime.h"
#include "domain_unwind.h"
#endif

typedef void (*discard_result)(struct host_context *, jobject, const void *);

/* HotSpot 8 leaves isCopy untouched on empty primitive arrays. Never read
 * the caller's potentially uninitialized output to preserve that behavior. */
#define GW_COPY_UNSET ((jboolean)2)

struct rpc_result {
  discard_result discard;
  jobject owner, token;
  const void *value;
  jboolean *copy_out;
  jboolean copy;
  int temporary;
};

struct callback_state {
  uint64_t module;
  int marshal_error, emergency;
};

struct jni_callback {
  struct host_context *context;
  struct fb_rpc *request;
#ifdef GW_DOMAIN_NONLOCAL
  struct gw_domain_rpc_scope *scope;
  struct rpc_result result;
#endif
};

#ifdef GW_DOMAIN_NONLOCAL_TEST
static void observe_result(struct jni_callback *call, int point,
                           uintptr_t value, uintptr_t token) {
  if (gw_domain_nonlocal_test_result) {
    gw_domain_nonlocal_test_result(point, call->request->api, value, token);
  }
}
#else
#define observe_result(call, point, value, token) ((void)0)
#endif

/* A producer returns from JNI before opening the native window. Keep its
 * inverse live until commit, including while preparing the reply fields. */
static void own_result(struct jni_callback *call, struct rpc_result owned) {
#ifdef GW_DOMAIN_NONLOCAL
  if (call->scope) {
    REQUIRE(!call->result.discard);
    call->result = owned;
    uint64_t mask = gw_nonlocal_mask_block();
    gw_domain_rpc_guard(call->scope, 0);
    gw_nonlocal_mask_restore(mask);
    return;
  }
#endif
  if (owned.temporary) {
    owned.discard(call->context, owned.owner, owned.value);
  }
  if (owned.copy_out) {
    *owned.copy_out = owned.copy;
  }
}

#ifdef GW_DOMAIN_NONLOCAL
static void settle_result(struct jni_callback *call, int abandoned) {
  struct rpc_result result = call->result;
  if (!result.discard) {
    return;
  }

  call->result = (struct rpc_result){0};
  /* These JNI release calls are permitted with a pending exception.
   * https://docs.oracle.com/en/java/javase/17/docs/specs/jni/design.html#exception-handling
   */
#ifdef GW_DOMAIN_NONLOCAL_TEST
  uintptr_t value = (uintptr_t)result.value, token = (uintptr_t)result.token;
#endif
  if (abandoned || result.temporary) {
    result.discard(call->context, result.owner, result.value);
  }
  if (abandoned) {
    if (result.token) {
      fh_drop_token(result.token);
    }
    call->request->result = (jvalue){0};
    observe_result(call, GW_UNWIND_RPC_RESULT_DISCARDED, value, token);
  } else if (result.copy_out) {
    *result.copy_out = result.copy;
  }
}
#endif

static void discard_local(struct host_context *c, jobject extra,
                          const void *reference) {
  JNIEnv *env = c->env;
  if (extra) {
    (*env)->DeleteLocalRef(env, extra);
  }
  if (reference) {
    (*env)->DeleteLocalRef(env, (jobject)reference);
  }
}

static void discard_global(struct host_context *c, jobject unused,
                           const void *reference) {
  (void)unused;
  (*c->env)->DeleteGlobalRef(c->env, (jobject)reference);
}

static void discard_weak(struct host_context *c, jobject unused,
                         const void *reference) {
  (void)unused;
  (*c->env)->DeleteWeakGlobalRef(c->env, (jweak)reference);
}

static void reference_result(struct jni_callback *call, jobject value,
                             int kind) {
  if (!value) {
    return;
  }

  discard_result discard = kind == H_LOCAL    ? discard_local
                           : kind == H_GLOBAL ? discard_global
                                              : discard_weak;
  jobject token = fh_add_ref(call->context, value, kind);
  if (!token) {
    discard(call->context, NULL, value);
    call->request->error = 2;
    return;
  }

  own_result(call, (struct rpc_result){
                       .discard = discard, .token = token, .value = value});
  call->request->result.l = token;
}

static void id_token_result(struct jni_callback *call, jobject token,
                            jobject member, jclass owner) {
  call->request->result.l = token;
  if (member || owner) {
    own_result(call, (struct rpc_result){.discard = discard_local,
                                         .owner = member,
                                         .value = owner,
                                         .temporary = 1});
  }
}

static void id_result(struct jni_callback *call, void *value, int kind,
                      const char *signature, jobject member, jclass owner) {
  jobject token = fh_add_id(call->context, value, kind, signature, owner);
  id_token_result(call, token, member, owner);
}

static void discard_frame(struct host_context *c, jobject unused,
                          const void *unused_value) {
  (void)unused;
  (void)unused_value;
  (*c->env)->PopLocalFrame(c->env, NULL);
  fh_drop_locals(c, c->local_depth);
  --c->local_depth;
}

static void push_frame_result(struct jni_callback *call, jint status) {
  if (status == JNI_OK) {
    ++call->context->local_depth;
    own_result(call, (struct rpc_result){.discard = discard_frame});
  }
  call->request->result.i = status;
}

static void discard_monitor(struct host_context *c, jobject object,
                            const void *unused) {
  (void)unused;
  if ((*c->env)->MonitorExit(c->env, object) != JNI_OK) {
    /* A failed inverse leaves the monitor's ownership uncertain. */
    _exit(125);
  }
}

static void monitor_enter_result(struct jni_callback *call, jobject object,
                                 jint status) {
  if (status == JNI_OK) {
    own_result(
        call, (struct rpc_result){.discard = discard_monitor, .owner = object});
  }
  call->request->result.i = status;
}

static void discard_chars(struct host_context *c, jobject string,
                          const void *chars) {
  (*c->env)->ReleaseStringChars(c->env, string, chars);
}

static void discard_utf_chars(struct host_context *c, jobject string,
                              const void *chars) {
  (*c->env)->ReleaseStringUTFChars(c->env, string, chars);
}

static void discard_string_critical(struct host_context *c, jobject string,
                                    const void *chars) {
  (*c->env)->ReleaseStringCritical(c->env, string, chars);
  --c->critical;
}

static void discard_array_critical(struct host_context *c, jobject array,
                                   const void *elements) {
  (*c->env)->ReleasePrimitiveArrayCritical(c->env, array, (void *)elements,
                                           JNI_ABORT);
  --c->critical;
}

#define DISCARD_ELEMENTS(type)                                                 \
  static void discard_##type##_elements(struct host_context *c, jobject array, \
                                        const void *elements) {                \
    fh_release_##type##_elements(c->env, (j##type##Array)array,                \
                                 (j##type *)elements, JNI_ABORT);              \
  }

DISCARD_ELEMENTS(boolean)
DISCARD_ELEMENTS(byte)
DISCARD_ELEMENTS(char)
DISCARD_ELEMENTS(short)
DISCARD_ELEMENTS(int)
DISCARD_ELEMENTS(long)
DISCARD_ELEMENTS(float)
DISCARD_ELEMENTS(double)
#undef DISCARD_ELEMENTS

static void pointer_result(struct jni_callback *call, jobject owner,
                           const void *value, discard_result discard,
                           jboolean copy, int critical) {
  if (!value) {
    return;
  }

  call->context->critical += critical;
  own_result(call,
             (struct rpc_result){.discard = discard,
                                 .owner = owner,
                                 .value = value,
                                 .copy_out = copy == GW_COPY_UNSET ? NULL : (jboolean *)call->request->a[1].l,
                                 .copy = copy});
  call->request->result.l = (jobject)value;
}

static inline int ensure_vm_local_frame(struct host_context *c) {
#if GW_ENTRY_LOCAL_REFERENCES
  if (c->entry_local_depth && c->local_depth == c->entry_local_depth &&
      !c->entry_vm_frame_pushed) {
    if ((*c->env)->PushLocalFrame(c->env, 512) != JNI_OK) {
      c->marshal_error = FB_FAILURE_MEMORY;
      return 0;
    }
    c->entry_vm_frame_pushed = 1;
  }
#else
  (void)c;
#endif
  return 1;
}

/* Already on the Host stack. Dispatch through the live CheckJNI/JVMTI
 * table captured at carrier registration, keeping the real env as x0.
 * Re-entering the public router here would classify the same call twice. */
static inline JNIEnv host_jni(struct host_context *c) {
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
  if (c->host_functions) return c->host_functions;
#endif
  return *c->env;
}

static jvalue invoke_vm(struct host_context *c, int api, const jvalue *args) {
  JNIEnv *env = c->env;
  jvalue result = {0};
  switch (api) {
#include "generated/host-invocations.inc"
    default:
      c->marshal_error = FB_FAILURE_ARGUMENT;
      break;
  }
  return result;
}

static void dispatch(struct jni_callback *call) {
  struct host_context *c = call->context;
  struct fb_rpc *r = call->request;
  JNIEnv *env = c->env;

#if FB_TRACK_JNI_HITS
  if (r->api == 14) {
    printf(
        "JNI_EXPECTED_FATAL stage=host-forward index=14 name=FatalError "
        "calls=%u\n",
        fb_total_hits(gw_host_bridge, 14));
  }
#endif

  if (r->api == FB_RPC_REPORT_FAILURE) {
    enum fb_failure kind = r->a[0].i;
    if (kind < FB_FAILURE_MEMORY || kind > FB_FAILURE_STATE) {
      kind = FB_FAILURE_STATE;
    }
    fh_throw(env, kind,
             kind == FB_FAILURE_DEPTH ? "Guest bridge nesting limit exceeded"
                                      : "Guest bridge request rejected");
    r->error = kind;
    r->result.i = JNI_ERR;
    return;
  }

#include "generated/host-jni.inc"
}

static struct callback_state prepare_callback(struct jni_callback *call) {
  struct host_context *c = call->context;
  struct fb_rpc *r = call->request;
  struct callback_state saved = {.module = c->module,
                                 .marshal_error = c->marshal_error,
                                 .emergency = c->emergency};
  c->module = r->module;
  c->marshal_error = 0;
  if (r == &fb_context_at(gw_host_bridge, c->id)->emergency) {
    c->emergency = 1;
  }
  return saved;
}

#if GW_DIRECT_HANDOFF
static void direct_dispatch(void *context, struct fb_rpc *frame) {
  struct jni_callback call = {.context = context, .request = frame};
  dispatch(&call);
}

static void direct_failure(void *context) {
  struct host_context *c = context;
  fh_throw(c->env, FB_FAILURE_STATE, "JNI bridge request failed");
  atomic_fetch_add(&gw_host_bridge->errors, 1);
}

void fh_service_direct(struct host_context *c, struct fb_rpc *frame) {
  gw_host_direct_callback(frame, c, &c->module, &c->marshal_error,
                          &c->emergency, &errno, direct_dispatch,
                          direct_failure);
}

static void co_generic_rpc(void *opaque, struct fb_rpc *frame) {
  fh_service_direct((struct host_context *)opaque, frame);
}

/* Match gw_host_direct_callback without allocating or copying a transport
   frame. The current Guest module may differ from that of the outer call. */
struct direct_callback_state {
  struct callback_state parent;
  int *errno_location;
  int host_errno;
};

static inline struct direct_callback_state begin_direct_callback(
    struct host_context *c, uint64_t module, int *errno_location) {
  struct direct_callback_state saved = {
      {c->module, c->marshal_error, c->emergency}, errno_location, *errno_location};
  c->module = module;
  c->marshal_error = 0;
  return saved;
}

static inline int end_direct_callback(struct host_context *c,
                                      struct direct_callback_state saved) {
  int failed = c->marshal_error;
  c->marshal_error = saved.parent.marshal_error;
  c->emergency = saved.parent.emergency;
  if (__builtin_expect(failed, 0)) {
    direct_failure(c);
  }
  c->module = saved.parent.module;
  *saved.errno_location = saved.host_errno;
  return failed;
}

static jint co_GetVersion(void *opaque) {
  (void)opaque;
  return gw_host_jni_version;
}

static jboolean co_ExceptionCheck(void *opaque) {
  struct host_context *c = opaque;
  return host_jni(c)->ExceptionCheck(c->env);
}

static void co_ExceptionClear(void *opaque) {
  struct host_context *c = opaque;
  host_jni(c)->ExceptionClear(c->env);
}

static inline int co_ref_try_fast(struct host_context *c, jobject ref,
                                  jobject *out) {
  (void)c;
  if (gw_vm_handles || !ref) {
    *out = ref;
    return 1;
  }
#if GW_ENTRY_LOCAL_REFERENCES && !GW_BAMBOO_CARRIER
  if (__builtin_expect(gw_entry_ref_tagged(ref), 1)) {
    jobject resolved = gw_entry_ref_fast_resolve(c->entry_ref, ref);
    if (__builtin_expect(resolved != NULL, 1)) {
      *out = resolved;
      return 1;
    }
  }
#endif
  return 0;
}

static inline jobject co_ref(struct host_context *c, jobject ref) {
  jobject resolved;
  if (__builtin_expect(co_ref_try_fast(c, ref, &resolved), 1)) {
    return resolved;
  }
  return fh_ref(c, ref);
}

#if !GW_BAMBOO_CARRIER
static __attribute__((noinline)) jint call_int_decoded(struct host_context *c,
                                                       jobject obj,
                                                       jmethodID method,
                                                       const jvalue *args) {
  jvalue values[FB_ARGS];
  jmethodID mid =
      fh_decode_method(c, (jobject)method, (jobject)args, 'A', values);
  if (!mid) {
    return 0;
  }
  jobject receiver = co_ref(c, obj);
  if (c->marshal_error) {
    return 0;
  }
  return host_jni(c)->CallIntMethodA(c->env, receiver, mid, values);
}

#endif

static jint co_CallIntMethodA(void *opaque, jobject obj, jmethodID method,
                              const jvalue *args, uint64_t module) {
  struct host_context *c = opaque;
  struct direct_callback_state saved = begin_direct_callback(c, module, &errno);
#if GW_BAMBOO_CARRIER
  jint result = host_jni(c)->CallIntMethodA(c->env, obj, method, args);
#else
  jmethodID mid =
      fh_cached_primitive_method(c, (jobject)method, args);
  jobject receiver;
  jint result;
  if (__builtin_expect(mid && co_ref_try_fast(c, obj, &receiver), 1)) {
    result = host_jni(c)->CallIntMethodA(c->env, receiver, mid, args);
  } else {
    result = call_int_decoded(c, obj, method, args);
  }
#endif
  return end_direct_callback(c, saved) ? 0 : result;
}

static inline int co_field_id_try_fast(struct host_context *c, jfieldID fid,
                                       jfieldID *out) {
#if GW_BAMBOO_CARRIER
  (void)c;
  *out = fid;
  return 1;
#else
  jobject tok = (jobject)fid;
  if (!tok) {
    *out = NULL;
    return 1;
  }
  /* c->field_cache is owned exclusively by this thread; relaxed load pairs with
     slow-path fh_id() locking whenever epoch changes. */
  uint64_t epoch =
      atomic_load_explicit(&gw_host_field_epoch, memory_order_relaxed);
  if (__builtin_expect(epoch == c->field_cache_epoch && epoch != UINT64_MAX,
                       1)) {
    size_t idx = fh_token_cache_index(tok, GW_FIELD_CACHE_SLOTS);
    struct field_cache_entry *e = &c->field_cache[idx];
    if (__builtin_expect(e->token == tok && e->value != NULL, 1)) {
      *out = (jfieldID)e->value;
      return 1;
    }
  }
  return 0;
#endif
}

static inline jfieldID co_field_id(struct host_context *c, jfieldID fid) {
  jfieldID resolved;
  if (__builtin_expect(co_field_id_try_fast(c, fid, &resolved), 1)) {
    return resolved;
  }
  return (jfieldID)fh_id(c, (jobject)fid, H_FIELD);
}

static jboolean co_IsSameObject(void *opaque, jobject a, jobject b) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject ra = co_ref(c, a);
  jobject rb = co_ref(c, b);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return JNI_FALSE;
  }
  jboolean res = host_jni(c)->IsSameObject(c->env, ra, rb);
  c->marshal_error = prev;
  return res;
}

static jsize co_GetArrayLength(void *opaque, jarray array) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jarray ra = (jarray)co_ref(c, array);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return 0;
  }
  jsize res = host_jni(c)->GetArrayLength(c->env, ra);
  c->marshal_error = prev;
  return res;
}

static void *co_GetDirectBufferAddress(void *opaque, jobject buf) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject rb = co_ref(c, buf);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return NULL;
  }
  void *res = host_jni(c)->GetDirectBufferAddress(c->env, rb);
  c->marshal_error = prev;
  return res;
}

static jlong co_GetDirectBufferCapacity(void *opaque, jobject buf) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject rb = co_ref(c, buf);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return -1;
  }
  jlong res = host_jni(c)->GetDirectBufferCapacity(c->env, rb);
  c->marshal_error = prev;
  return res;
}

/* VM slots receive real handles. Both dispatchers must still keep the carrier
 * alive while a successful critical access is outstanding. */
static void *slot_GetPrimitiveArrayCritical(struct host_context *c, jarray array,
                                           jboolean *isCopy) {
  void *res = host_jni(c)->GetPrimitiveArrayCritical(c->env, array, isCopy);
  if (res) c->critical++;
  return res;
}

static __attribute__((noinline, cold)) void *co_GetPrimitiveArrayCritical_slow(
    struct host_context *c, jarray array, jboolean *isCopy) {
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jarray ra = (jarray)fh_ref(c, array);
  if (c->marshal_error) {
    c->marshal_error = prev;
    return NULL;
  }
  void *res = slot_GetPrimitiveArrayCritical(c, ra, isCopy);
  c->marshal_error = prev;
  return res;
}

static void *co_GetPrimitiveArrayCritical(void *opaque, jarray array,
                                          jboolean *isCopy) {
  struct host_context *c = opaque;
  jobject ra;
  if (__builtin_expect(!co_ref_try_fast(c, array, &ra), 0)) {
    return co_GetPrimitiveArrayCritical_slow(c, array, isCopy);
  }
  return slot_GetPrimitiveArrayCritical(c, (jarray)ra, isCopy);
}

static void slot_ReleasePrimitiveArrayCritical(struct host_context *c, jarray array,
                                               void *carray, jint mode) {
  if (c->critical) c->critical--;
  host_jni(c)->ReleasePrimitiveArrayCritical(c->env, array, carray, mode);
}

static __attribute__((noinline, cold)) void
co_ReleasePrimitiveArrayCritical_slow(struct host_context *c, jarray array,
                                      void *carray, jint mode) {
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jarray ra = (jarray)fh_ref(c, array);
  if (c->marshal_error) {
    c->marshal_error = prev;
    return;
  }
  host_jni(c)->ReleasePrimitiveArrayCritical(c->env, ra, carray, mode);
  if (c->critical) {
    c->critical--;
  }
  c->marshal_error = prev;
}

static void co_ReleasePrimitiveArrayCritical(void *opaque, jarray array,
                                             void *carray, jint mode) {
  struct host_context *c = opaque;
  jobject ra;
  if (__builtin_expect(!co_ref_try_fast(c, array, &ra), 0)) {
    co_ReleasePrimitiveArrayCritical_slow(c, array, carray, mode);
    return;
  }
  slot_ReleasePrimitiveArrayCritical(c, (jarray)ra, carray, mode);
}

static void co_GetByteArrayRegion(void *opaque, jbyteArray array, jsize start,
                                  jsize len, jbyte *buf) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jbyteArray ra = (jbyteArray)co_ref(c, array);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return;
  }
  host_jni(c)->GetByteArrayRegion(c->env, ra, start, len, buf);
  c->marshal_error = prev;
}

static void co_SetByteArrayRegion(void *opaque, jbyteArray array, jsize start,
                                  jsize len, const jbyte *buf) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jbyteArray ra = (jbyteArray)co_ref(c, array);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return;
  }
  host_jni(c)->SetByteArrayRegion(c->env, ra, start, len, buf);
  c->marshal_error = prev;
}

static jbyte *co_GetByteArrayElements(void *opaque, jbyteArray array,
                                      jboolean *isCopy) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jbyteArray ra = (jbyteArray)co_ref(c, array);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return NULL;
  }
  jbyte *res = fh_get_byte_elements(c->env, ra, isCopy);
  c->marshal_error = prev;
  return res;
}

static void co_ReleaseByteArrayElements(void *opaque, jbyteArray array,
                                        jbyte *elems, jint mode) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jbyteArray ra = (jbyteArray)co_ref(c, array);
  if (__builtin_expect(c->marshal_error, 0)) {
    c->marshal_error = prev;
    return;
  }
  fh_release_byte_elements(c->env, ra, elems, mode);
  c->marshal_error = prev;
}

// clang-format off
#define CO_GET_FIELD(Name, Type)                                              \
  static __attribute__((noinline, cold)) Type co_Get##Name##Field_slow(       \
      struct host_context *c, jobject obj, jfieldID fid) {                    \
    int prev = c->marshal_error;                                              \
    c->marshal_error = 0;                                                     \
    jobject ro = co_ref(c, obj);                                              \
    jfieldID rf = co_field_id(c, fid);                                        \
    if (c->marshal_error) {                                                   \
      c->marshal_error = prev;                                                \
      return (Type)0;                                                         \
    }                                                                         \
    Type res = host_jni(c)->Get##Name##Field(c->env, ro, rf);                   \
    c->marshal_error = prev;                                                  \
    return res;                                                               \
  }                                                                           \
  static Type co_Get##Name##Field(void *opaque, jobject obj, jfieldID fid) {  \
    struct host_context *c = opaque;                                          \
    jobject ro;                                                               \
    jfieldID rf;                                                              \
    if (__builtin_expect(co_ref_try_fast(c, obj, &ro) &&                      \
                             co_field_id_try_fast(c, fid, &rf),               \
                         1)) {                                                \
      return host_jni(c)->Get##Name##Field(c->env, ro, rf);                     \
    }                                                                         \
    return co_Get##Name##Field_slow(c, obj, fid);                             \
  }

#define CO_SET_FIELD(Name, Type)                                              \
  static __attribute__((noinline, cold)) void co_Set##Name##Field_slow(       \
      struct host_context *c, jobject obj, jfieldID fid, Type val) {          \
    int prev = c->marshal_error;                                              \
    c->marshal_error = 0;                                                     \
    jobject ro = co_ref(c, obj);                                              \
    jfieldID rf = co_field_id(c, fid);                                        \
    if (c->marshal_error) {                                                   \
      c->marshal_error = prev;                                                \
      return;                                                                 \
    }                                                                         \
    host_jni(c)->Set##Name##Field(c->env, ro, rf, val);                         \
    c->marshal_error = prev;                                                  \
  }                                                                           \
  static void co_Set##Name##Field(void *opaque, jobject obj, jfieldID fid,    \
                                  Type val) {                                 \
    struct host_context *c = opaque;                                          \
    jobject ro;                                                               \
    jfieldID rf;                                                              \
    if (__builtin_expect(co_ref_try_fast(c, obj, &ro) &&                      \
                             co_field_id_try_fast(c, fid, &rf),               \
                         1)) {                                                \
      host_jni(c)->Set##Name##Field(c->env, ro, rf, val);                       \
      return;                                                                 \
    }                                                                         \
    co_Set##Name##Field_slow(c, obj, fid, val);                               \
  }
// clang-format on

CO_GET_FIELD(Boolean, jboolean)
CO_GET_FIELD(Byte, jbyte)
CO_GET_FIELD(Char, jchar)
CO_GET_FIELD(Short, jshort)
CO_GET_FIELD(Int, jint)
CO_GET_FIELD(Long, jlong)
CO_GET_FIELD(Float, jfloat)
CO_GET_FIELD(Double, jdouble)

CO_SET_FIELD(Boolean, jboolean)
CO_SET_FIELD(Byte, jbyte)
CO_SET_FIELD(Char, jchar)
CO_SET_FIELD(Short, jshort)
CO_SET_FIELD(Int, jint)
CO_SET_FIELD(Long, jlong)
CO_SET_FIELD(Float, jfloat)
CO_SET_FIELD(Double, jdouble)
#undef CO_GET_FIELD
#undef CO_SET_FIELD

static jobject co_GetObjectField(void *opaque, jobject obj, jfieldID fid) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject ro = co_ref(c, obj);
  jfieldID rf = co_field_id(c, fid);
  if (c->marshal_error || !ensure_vm_local_frame(c)) {
    c->marshal_error = prev;
    return NULL;
  }
  jobject val = host_jni(c)->GetObjectField(c->env, ro, rf);
  jobject tok = NULL;
  if (val) {
    tok = fh_add_ref(c, val, H_LOCAL);
    if (!tok) {
      host_jni(c)->DeleteLocalRef(c->env, val);
    }
  }
  c->marshal_error = prev;
  return tok;
}

static void co_SetObjectField(void *opaque, jobject obj, jfieldID fid,
                              jobject val) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject ro = co_ref(c, obj);
  jfieldID rf = co_field_id(c, fid);
  jobject rv = co_ref(c, val);
  if (c->marshal_error) {
    c->marshal_error = prev;
    return;
  }
  host_jni(c)->SetObjectField(c->env, ro, rf, rv);
  c->marshal_error = prev;
}

static void co_DeleteLocalRef(void *opaque, jobject ref) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject rr = co_ref(c, ref);
  if (c->marshal_error) {
    c->marshal_error = prev;
    return;
  }
  host_jni(c)->DeleteLocalRef(c->env, rr);
  fh_drop_token(ref);
  c->marshal_error = prev;
}

static jobject co_NewLocalRef(void *opaque, jobject ref) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject rr = co_ref(c, ref);
  if (c->marshal_error || !ensure_vm_local_frame(c)) {
    c->marshal_error = prev;
    return NULL;
  }
  jobject val = host_jni(c)->NewLocalRef(c->env, rr);
  jobject tok = NULL;
  if (val) {
    tok = fh_add_ref(c, val, H_LOCAL);
    if (!tok) {
      host_jni(c)->DeleteLocalRef(c->env, val);
    }
  }
  c->marshal_error = prev;
  return tok;
}

static jint co_PushLocalFrame(void *opaque, jint capacity) {
  struct host_context *c = opaque;
  jint status = host_jni(c)->PushLocalFrame(c->env, capacity);
  if (status == JNI_OK) {
    c->local_depth++;
  }
  return status;
}

static jobject co_PopLocalFrame(void *opaque, jobject result) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject rr = co_ref(c, result);
  if (c->marshal_error) {
    c->marshal_error = prev;
    return NULL;
  }
  jobject promoted = host_jni(c)->PopLocalFrame(c->env, rr);
  fh_drop_locals(c, c->local_depth);
  c->local_depth--;
  jobject tok = NULL;
  if (promoted) {
    tok = fh_add_ref(c, promoted, H_LOCAL);
    if (!tok) {
      host_jni(c)->DeleteLocalRef(c->env, promoted);
    }
  }
  c->marshal_error = prev;
  return tok;
}

static jclass co_GetObjectClass(void *opaque, jobject obj) {
  struct host_context *c = opaque;
  int prev = c->marshal_error;
  c->marshal_error = 0;
  jobject ro = co_ref(c, obj);
  if (c->marshal_error || !ensure_vm_local_frame(c)) {
    c->marshal_error = prev;
    return NULL;
  }
  jclass val = host_jni(c)->GetObjectClass(c->env, ro);
  jclass tok = NULL;
  if (val) {
    tok = (jclass)fh_add_ref(c, val, H_LOCAL);
    if (!tok) {
      host_jni(c)->DeleteLocalRef(c->env, val);
    }
  }
  c->marshal_error = prev;
  return tok;
}

#if defined(__ANDROID__) && defined(__aarch64__)
#include "generated/host-methods.inc"

static jobject slot_PopLocalFrame(struct host_context *c, jobject result) {
  jobject promoted = host_jni(c)->PopLocalFrame(c->env, result);
  c->local_depth--;
  return promoted;
}

/* The VM only supplies the validated carrier and the registered fifth
   argument. The leaf trampoline loads a live VM table entry. Typed calls
   still run the same array, critical and local-reference bookkeeping. */
_Static_assert(sizeof(struct gw_jni_route_slot_v1) == 16 &&
                   offsetof(struct gw_jni_route_slot_v1, arg5) == 8,
               "ARM64 HotSpot slot dispatch ABI");
#define GW_SLOT_INDEX(name) (offsetof(struct JNINativeInterface, name) / sizeof(void *))
#define GW_ROUTE_LEAF(name)                                                   \
  [GW_SLOT_INDEX(name)] = {gw_host_vm_callout, offsetof(struct JNINativeInterface, name)}
#define GW_ROUTE_TYPED(name)                                                  \
  [GW_SLOT_INDEX(name)] = {(const void *)gw_host_callout, (uintptr_t)co_##name}
#define GW_ROUTE_METHOD(name)                                                 \
  [GW_SLOT_INDEX(name)] = {(const void *)gw_host_callout, (uintptr_t)slot_##name}
__attribute__((visibility("hidden")))
const struct gw_jni_route_slot_v1 gw_host_vm_slots[GW_JNI_MAX_SLOTS] = {
#include "generated/host-routes.inc"
};
#undef GW_ROUTE_METHOD
#undef GW_ROUTE_TYPED
#undef GW_ROUTE_LEAF
#undef GW_SLOT_INDEX
#endif

const struct gw_host_callout_table gw_host_callout_table = {
    .callout = (const void *)gw_host_callout,
    .generic_rpc = co_generic_rpc,
    .GetVersion = co_GetVersion,
    .ExceptionCheck = co_ExceptionCheck,
    .ExceptionClear = co_ExceptionClear,
    .IsSameObject = co_IsSameObject,
    .GetArrayLength = co_GetArrayLength,
    .GetDirectBufferAddress = co_GetDirectBufferAddress,
    .GetDirectBufferCapacity = co_GetDirectBufferCapacity,
    .GetPrimitiveArrayCritical = co_GetPrimitiveArrayCritical,
    .ReleasePrimitiveArrayCritical = co_ReleasePrimitiveArrayCritical,
    .GetByteArrayRegion = co_GetByteArrayRegion,
    .SetByteArrayRegion = co_SetByteArrayRegion,
    .GetByteArrayElements = co_GetByteArrayElements,
    .ReleaseByteArrayElements = co_ReleaseByteArrayElements,
    .GetBooleanField = co_GetBooleanField,
    .GetByteField = co_GetByteField,
    .GetCharField = co_GetCharField,
    .GetShortField = co_GetShortField,
    .GetIntField = co_GetIntField,
    .GetLongField = co_GetLongField,
    .GetFloatField = co_GetFloatField,
    .GetDoubleField = co_GetDoubleField,
    .GetObjectField = co_GetObjectField,
    .SetBooleanField = co_SetBooleanField,
    .SetByteField = co_SetByteField,
    .SetCharField = co_SetCharField,
    .SetShortField = co_SetShortField,
    .SetIntField = co_SetIntField,
    .SetLongField = co_SetLongField,
    .SetFloatField = co_SetFloatField,
    .SetDoubleField = co_SetDoubleField,
    .SetObjectField = co_SetObjectField,
    .DeleteLocalRef = co_DeleteLocalRef,
    .NewLocalRef = co_NewLocalRef,
    .PushLocalFrame = co_PushLocalFrame,
    .PopLocalFrame = co_PopLocalFrame,
    .GetObjectClass = co_GetObjectClass,
    .CallIntMethodA = co_CallIntMethodA,
#if defined(__ANDROID__) && defined(__aarch64__)
    .vm_slots = gw_host_vm_slots,
#endif
};
#endif

static void restore_callback(struct jni_callback *call,
                             struct callback_state saved) {
  struct host_context *c = call->context;
  struct fb_rpc *r = call->request;
  if (c->marshal_error && !r->error) {
    r->error = c->marshal_error;
  }
  c->marshal_error = saved.marshal_error;
  c->emergency = saved.emergency;
  if (r->error) {
    fh_throw(c->env, FB_FAILURE_STATE, "JNI bridge request failed");
    atomic_fetch_add(&gw_host_bridge->errors, 1);
  }
  c->module = saved.module;
}

/* Serve one claimed JNI request. The landing, resource state and cleanup must
 * survive through publication of the response to the still-parked Guest RPC. */
static void serve_callback(struct jni_callback *call, int sequence, int recover,
                           uint64_t admission_mask) {
  struct host_context *c = call->context;
  struct fb_rpc *r = call->request;
  int saved_errno = errno;
#if GW_RPC_PROFILE
  unsigned handoff_depth = (unsigned)r->depth;
  struct gw_handoff_row *handoff = gw_rpc_peer_handoff((unsigned)c->id);
  if (handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_dispatch(handoff, handoff_depth);
  }
  if (r->api >= 0) {
    gw_rpc_served((unsigned)r->api);
  }
#endif
  GW_RPC_SCOPE(glue, GW_RPC_HOST_JNI_GLUE, -1);

  struct callback_state saved = prepare_callback(call);

#ifdef GW_DOMAIN_NONLOCAL
  struct gw_domain_rpc_scope scope;
  int abandoned = 0;
  if (recover) {
    call->scope = &scope;
    if (!sigsetjmp(scope.unwind.landing, 0)) {
      gw_domain_rpc_enter(&scope);
      /* GetVersion is served from the cached Host value in pure C. */
      if (r->api == 0) {
        gw_domain_rpc_guard(&scope, 0);
      }
      gw_nonlocal_mask_restore(admission_mask);
      if (r->api == 0) {
        GW_UNWIND_POINT(GW_UNWIND_RPC_READY);
      }
      dispatch(call);
#ifdef GW_DOMAIN_NONLOCAL_TEST
      if (call->result.discard) {
        observe_result(call, GW_UNWIND_RPC_RESULT_OWNED,
                       (uintptr_t)call->result.value,
                       (uintptr_t)call->result.token);
      }
#endif
    } else {
      abandoned = 1;
    }
  } else
#else
  (void)recover;
  (void)admission_mask;
#endif
  {
    dispatch(call);
  }
#ifdef GW_DOMAIN_NONLOCAL
  uint64_t cleanup_mask = recover ? gw_nonlocal_mask_block() : 0;
  if (recover) {
    gw_domain_rpc_guard(&scope, 1);
    settle_result(call, abandoned);
  }
#endif

  restore_callback(call, saved);
  GW_RPC_SCOPE_END(glue);
  errno = saved_errno;
  atomic_store(&r->active, 0);

#if GW_RPC_PROFILE
  if (handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_complete(handoff, handoff_depth);
  }
#endif
  atomic_store_explicit(&r->response, sequence, memory_order_release);
#ifdef GW_DOMAIN_NONLOCAL
  if (recover && !gw_domain_rpc_leave(&scope, admission_mask)) {
    gw_nonlocal_mask_restore(cleanup_mask);
  }
#endif
#ifdef GW_DOMAIN_JNI
  extern int gw_domain_host_active(void);
  if (gw_domain_host_active()) {
    return;
  }
#endif
  fb_event_notify(&fb_context_at(gw_host_bridge, c->id)->guest_event);
}

void fh_service(struct host_context *c, struct fb_rpc *r) {
  int sequence = atomic_load_explicit(&r->request, memory_order_acquire);
  if (sequence == atomic_load(&r->response)) {
    return;
  }

  int recover = 0;
  uint64_t admission_mask = 0;
#ifdef GW_DOMAIN_NONLOCAL
  recover = gw_domain_rpc_recoverable();
  if (recover) {
    admission_mask = gw_nonlocal_mask_block();
  }
#endif
  if (atomic_exchange(&r->active, 1)) {
#ifdef GW_DOMAIN_NONLOCAL
    if (recover) {
      gw_nonlocal_mask_restore(admission_mask);
    }
#endif
    return;
  }

  struct jni_callback call = {.context = c, .request = r};
  serve_callback(&call, sequence, recover, admission_mask);
}
