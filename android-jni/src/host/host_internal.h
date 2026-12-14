#ifndef GW_HOST_INTERNAL_H
#define GW_HOST_INTERNAL_H
#include <jni.h>
#include <ffi.h>
#include <pthread.h>
#include "full_bridge.h"
#include "entry_references.h"
#include "loader_backend_internal.h"
#include "jni_capabilities.h"
#if defined(__ANDROID__) && defined(__aarch64__)
#include "internal/dlopen_scope_plan.h"
#endif
#pragma GCC visibility push(hidden)

#if defined(__ANDROID__) && defined(GW_DOMAIN_JNI) && \
    !defined(GW_DOMAIN_NONLOCAL)
#define GW_ENTRY_LOCAL_REFERENCES 1
#else
#define GW_ENTRY_LOCAL_REFERENCES 0
#endif

struct gw_host_bridge_config;
int full_host_start(struct full_bridge **, JNIEnv *,
                    const struct gw_host_bridge_config *);
struct gw_jni_bootstrap;
int full_host_ready(const struct gw_jni_bootstrap *);
int full_host_shutdown(void);

/* Internal Host-only state. Never included by the GNU Guest. */
enum { H_LOCAL = 1, H_GLOBAL, H_WEAK, H_METHOD, H_FIELD };

#define GW_FIELD_CACHE_SLOTS 32
#define GW_REF_CACHE_SLOTS 32
#define GW_METHOD_CACHE_SLOTS 32
#define GW_METHOD_CACHE_MAX_ARGS 16

struct field_cache_entry {
  jobject token;
  jfieldID value;
};

struct ref_cache_entry {
  jobject token;
  jobject value;
};

struct method_cache_entry {
  jobject token;
  jmethodID value;
  int count;
  int primitive_only;
  char types[GW_METHOD_CACHE_MAX_ARGS];
};

struct host_context {
  JNIEnv *env;
#if GW_ENTRY_LOCAL_REFERENCES && defined(__aarch64__) && !GW_RPC_PROFILE
  /* Live VM table, never a copy of its slots. Owned by the selected VM. */
  JNIEnv host_functions;
#endif
  int id, depth, critical, command_error;
  /* The carrier saves these four words as one invocation-local snapshot. */
  int local_depth, entry_local_depth, entry_vm_frame_pushed, marshal_error;
  int emergency;
  uint64_t module;
#if GW_ENTRY_LOCAL_REFERENCES && !GW_BAMBOO_CARRIER
  struct entry_local_frame *entry_ref;
#endif
  uint64_t unloading_module;
  int unload_unbind_failed;
#if GW_ENTRY_LOCAL_REFERENCES && defined(__aarch64__) && !GW_RPC_PROFILE
  /* The GNU carrier changes its current module on each nested entry. */
  const uint64_t *guest_module;
  int *host_errno;
#endif
#if !GW_BAMBOO_CARRIER
  uint64_t field_cache_epoch;
  uint64_t ref_cache_epoch;
  uint64_t method_cache_epoch;
  struct field_cache_entry field_cache[GW_FIELD_CACHE_SLOTS];
  struct ref_cache_entry ref_cache[GW_REF_CACHE_SLOTS];
  struct method_cache_entry method_cache[GW_METHOD_CACHE_SLOTS];
#endif
  char diagnostic[512];
};

/* Only libffi entries need the full signature plan. Its CIF borrows the
 * argument vector until the closure has been retired. */
struct binding_ffi {
  ffi_closure *closure;
  ffi_cif cif;
  struct gw_jni_plan plan;
  ffi_type *args[];
};

struct binding {
  /* Keep the target, provider and scope in one read-only ARM64 line. */
  uintptr_t guest;
  uint64_t module;
  struct fb_code_origin origin;
#if defined(__ANDROID__) && defined(__aarch64__)
  struct gw_dlopen_scope_plan scope;
#endif
  void *code;
  const char *sig;
  struct binding_ffi *ffi;
  uint32_t native_shape;
  char result;
#if GW_ENTRY_LOCAL_REFERENCES && defined(__aarch64__)
  uint8_t stack_words;
#endif
#if GW_ENTRY_LOCAL_REFERENCES
  int entry_local;
#if defined(__aarch64__)
  uint8_t fast_callin; /* 1 = full (FP or stack), 2 = int registers only */
  uint16_t fast_slot;
#endif
#endif
#if defined(__ANDROID__) && defined(__aarch64__)
  /* The counter fallback writes on entry and exit. Keep those writes off
     the cache lines the other carriers read to marshal calls. */
  _Alignas(64) _Atomic int active;
#else
  _Atomic int active;
#endif
};
extern struct full_bridge *gw_host_bridge;
extern JavaVM *gw_host_vm;
extern jint gw_host_jni_version;
#if GW_BAMBOO_CARRIER
#define gw_vm_handles 1
extern JNIEnv gw_vm_functions;
int fh_enable_vm_array_cache(void);
#else
#define gw_vm_handles 0
#endif
extern __thread struct host_context *gw_host_current;
extern _Atomic uint64_t gw_host_field_epoch;
extern _Atomic uint64_t gw_host_method_epoch;
extern jclass gw_host_helper_class;
extern jmethodID gw_host_describe_method, gw_host_declaring_method;
#if GW_BAMBOO_CARRIER
/* No token store or ID cache is linked into the VM-owned library. */
static inline jobject fh_add_ref(struct host_context *c, jobject ref, int kind) {
  (void)c;
  (void)kind;
  return ref;
}
static inline jobject fh_ref(struct host_context *c, jobject ref) {
  (void)c;
  return ref;
}
static inline void *fh_id(struct host_context *c, jobject id, int kind) {
  (void)c;
  (void)kind;
  return (void *)id;
}
static inline void fh_drop_token(jobject token) { (void)token; }
static inline void fh_drop_locals(struct host_context *c, int depth) {
  (void)c;
  (void)depth;
}
static inline void sweep_ids(JNIEnv *env, int all) {
  (void)env;
  (void)all;
}
#else
jobject fh_add_ref(struct host_context *, jobject, int);
#if GW_ENTRY_LOCAL_REFERENCES
int fh_add_entry_refs(struct host_context *, struct entry_local_frame *,
                      jvalue *, const int *slots, int count);
#endif
void fh_add_local_args(struct host_context *, jvalue *, const int *slots,
                       int count);
jobject fh_ref(struct host_context *, jobject);
void *fh_id(struct host_context *, jobject, int);
void fh_drop_token(jobject);
void fh_drop_locals(struct host_context *, int);
void sweep_ids(JNIEnv *, int);
#endif
jobject fh_add_id(struct host_context *, void *, int, const char *, jclass);
jobject fh_cached_id(struct host_context *, void *, int, const char *, jclass);
void fh_throw(JNIEnv *, enum fb_failure, const char *);

enum { GW_DOMAIN_CONTEXT_BUSY = 1 };

struct gw_adoption_failure {
  const char *stage;
  int code;
};
int gw_domain_context_start(struct host_context *, struct gw_adoption_failure *);
int gw_domain_context_stop(struct host_context *, int thread_exiting);
int fh_on_shutdown_owner(void);
int fh_release_application_context(JNIEnv *env);
jclass fh_declaring_class(struct host_context *, jobject);
jobject fh_add_reflected_method(struct host_context *, jmethodID, jobject,
                                jclass);
int fh_decode(struct host_context *, jobject, jobject, char, jvalue *);

#if !GW_BAMBOO_CARRIER
static inline size_t fh_token_cache_index(jobject token, size_t slots) {
  uintptr_t bits = (uintptr_t)token;
  return (size_t)((bits ^ (bits >> 32) ^ (bits >> 16)) & (slots - 1));
}

/* Only primitive arguments may be passed to the VM without translating
   Guest reference tokens. A miss goes through the ordinary decoder. */
static inline jmethodID fh_cached_primitive_method(struct host_context *c,
                                                   jobject token,
                                                   const jvalue *args) {
  uint64_t epoch =
      atomic_load_explicit(&gw_host_method_epoch, memory_order_acquire);
  if (epoch == UINT64_MAX || epoch != c->method_cache_epoch) {
    return NULL;
  }
  const struct method_cache_entry *entry =
      &c->method_cache[fh_token_cache_index(token, GW_METHOD_CACHE_SLOTS)];
  return entry->token == token && entry->primitive_only &&
                 (args || !entry->count)
             ? entry->value
             : NULL;
}

#endif

jmethodID fh_decode_method(struct host_context *, jobject, jobject, char,
                           jvalue *);
void fh_service(struct host_context *, struct fb_rpc *);
void fh_service_direct(struct host_context *, struct fb_rpc *);
struct host_context *fh_context(JNIEnv *, struct gw_loader_error *);
jvalue fh_command(struct host_context *, int, uintptr_t, const char *,
                  jvalue *);
jvalue fh_native_command(struct host_context *, const struct binding *,
                         const jvalue *);
struct binding *make_binding(uint64_t, uintptr_t, const struct fb_code_origin *,
                             const char *, struct gw_loader_error *);
int fh_check_bindings(uint64_t);
int release_bindings(uint64_t);
int fh_rollback_bindings(uint64_t);
void fh_bindings_finish(void);
const char *fh_binding_backend(void);
int release_registrations(JNIEnv *, uint64_t);
jint fh_transport_load(JNIEnv *, uint64_t, const char *,
                       struct gw_loader_error *);
int fh_transport_close(JNIEnv *, uint64_t, struct gw_loader_error *);
int fh_transport_find(JNIEnv *, uint64_t, const char *, const char *, void **,
                      struct gw_loader_error *);
jint fh_register(struct host_context *, jclass, const JNINativeMethod *, jint);
jint fh_unregister(struct host_context *, jclass);
void fh_array_copy_start(int, int);
void fh_array_copy_finish(void);
// clang-format off
#define ARRAY_COPY_DECL(type) \
  j##type *fh_get_##type##_elements(JNIEnv *, j##type##Array, jboolean *); \
  void fh_release_##type##_elements(JNIEnv *, j##type##Array, \
                                    j##type *, jint);
// clang-format on

ARRAY_COPY_DECL(boolean)
ARRAY_COPY_DECL(byte)
ARRAY_COPY_DECL(char)
ARRAY_COPY_DECL(short)
ARRAY_COPY_DECL(int)
ARRAY_COPY_DECL(long)
ARRAY_COPY_DECL(float)
ARRAY_COPY_DECL(double)
#undef ARRAY_COPY_DECL
#pragma GCC visibility pop
#endif
