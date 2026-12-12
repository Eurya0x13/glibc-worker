#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include "host_internal.h"
#include "id_intern.h"
#include "slot_store.h"
#include "resource_limits.h"

struct method_parameters {
  int count; /* Negative when the descriptor cannot be used for a call. */
  char types[];
};

/* C owns VM references and method parameter types; the backend owns stable
   slots and dense per-context local indexes. All accesses hold handles_lock.
   Tokens are private opaque values, never raw VM pointers or Guest
   dereferences. */
struct handle {
  void *value;
  int kind, owner;
  jweak clazz;
  struct method_parameters *parameters;
};
static struct gw_slot_store *handles;
static pthread_mutex_t handles_lock = PTHREAD_MUTEX_INITIALIZER;
_Atomic uint64_t gw_host_field_epoch;
#define field_epoch gw_host_field_epoch
static _Atomic uint64_t ref_epoch;
static _Atomic uint64_t method_epoch;
static uint64_t id_revision; /* Protected by handles_lock. */

static inline size_t token_cache_index(jobject token, size_t slots) {
  uintptr_t bits = (uintptr_t)token;
  return (size_t)((bits ^ (bits >> 32) ^ (bits >> 16)) & (slots - 1));
}

static inline void bump_epoch(_Atomic uint64_t *target) {
  uint64_t epoch = atomic_load_explicit(target, memory_order_relaxed);
  if (epoch != UINT64_MAX) {
    atomic_store_explicit(target, epoch + 1, memory_order_release);
  }
}

static struct handle *get_handle(jobject token) {
  return gw_slot_get(handles, (uint64_t)(uintptr_t)token);
}

static struct handle *insert_handle(int owner, int level, uint64_t *token) {
  if (!handles) {
    handles = fh_slot_create(sizeof(struct handle), _Alignof(struct handle),
                             FB_CONTEXTS, GW_HANDLE_INITIAL_CAPACITY);
  }

  return gw_slot_insert(handles, owner, level, token);
}

static void handle_error(struct host_context *c, enum fb_failure kind,
                         const char *message) {
  if (gw_host_bridge) {
    atomic_fetch_add(&gw_host_bridge->errors, 1);
  }

  if (c) {
    c->marshal_error = kind;
    fh_throw(c->env, kind, message);
  }
}

static void adjust_count(int kind, int delta) {
  if (!gw_host_bridge) {
    return;
  }

  if (kind == H_LOCAL) {
#ifdef GW_TEST_LOCAL_REF_COUNTS
    atomic_fetch_add(&gw_host_bridge->live_local, delta);
#endif
  } else if (kind == H_GLOBAL) {
    atomic_fetch_add(&gw_host_bridge->live_global, delta);
  } else if (kind == H_WEAK) {
    atomic_fetch_add(&gw_host_bridge->live_weak, delta);
  }
}

static int valid_local_owner(struct host_context *c) {
  return c && c->id >= 0 && c->id < fb_context_capacity(gw_host_bridge);
}

#if GW_ENTRY_LOCAL_REFERENCES
static struct entry_local_frame *carrier_frame(struct host_context *c) {
  return c && c == gw_host_current ? c->entry_ref : NULL;
}

int fh_add_entry_refs(struct host_context *c, struct entry_local_frame *frame,
                      jvalue *args, const int *slots, int count) {
  if (!c || c != gw_host_current ||
      !gw_entry_refs_begin(&c->entry_ref, frame, c->local_depth, args, slots,
                           count)) {
    return 0;
  }

#ifdef GW_TEST_LOCAL_REF_COUNTS
  if (count) {
    adjust_count(H_LOCAL, count);
  }
#endif
  return 1;
}

static jobject add_frame_local(struct host_context *c, jobject value) {
  struct entry_local_frame *frame = carrier_frame(c);
  if (!frame) {
    return NULL;
  }

  jobject token = gw_entry_refs_add(frame, c->local_depth, value);
#ifdef GW_TEST_LOCAL_REF_COUNTS
  if (token) {
    adjust_count(H_LOCAL, 1);
  }
#endif
  return token;
}
#endif

static jobject add_ref_locked(struct host_context *c, jobject value, int kind) {
  uint64_t token;
  struct handle *h =
      insert_handle(kind == H_LOCAL ? c->id : -1,
                    kind == H_LOCAL ? c->local_depth : 0, &token);
  if (h) {
    h->value = value;
    h->kind = kind;
    h->owner = c ? c->id : -1;
    adjust_count(kind, 1);
  }
  return (jobject)(uintptr_t)token;
}

/* On allocation failure the caller retains ownership of the VM reference.
   Local values may be borrowed (native parameters), so this layer must not
   delete them. Generated NewGlobalRef/NewWeakGlobalRef callers roll back. */
jobject fh_add_ref(struct host_context *c, jobject value, int kind) {
  if (!value) {
    return NULL;
  }
  if (kind < H_LOCAL || kind > H_WEAK ||
      (kind == H_LOCAL && !valid_local_owner(c))) {
    handle_error(c, FB_FAILURE_ARGUMENT, "Invalid JNI reference owner or kind");
    return NULL;
  }

#if GW_ENTRY_LOCAL_REFERENCES
  if (kind == H_LOCAL) {
    jobject token = add_frame_local(c, value);
    if (token) {
      return token;
    }
  }
#endif

  pthread_mutex_lock(&handles_lock);
  jobject token = add_ref_locked(c, value, kind);
  pthread_mutex_unlock(&handles_lock);

  if (!token) {
    handle_error(c, FB_FAILURE_MEMORY,
                 "Cannot allocate bridge reference token");
  }
  return token;
}

/* slots lists the non-null receiver and reference arguments, in JNI order.
   Equal VM references still get independent tokens owned by the same frame. */
void fh_add_local_args(struct host_context *c, jvalue *args, const int *slots,
                       int count) {
  if (!valid_local_owner(c)) {
    for (int i = 0; i < count; i++) {
      jvalue *arg = &args[slots[i]];
      arg->l = fh_add_ref(c, arg->l, H_LOCAL);
    }
    return;
  }

#if GW_ENTRY_LOCAL_REFERENCES
  struct entry_local_frame *frame = carrier_frame(c);
  if (frame) {
    gw_entry_refs_mark_shared(frame);
  }
#endif

  int failures = 0;
  pthread_mutex_lock(&handles_lock);
  for (int i = 0; i < count; i++) {
    jvalue *arg = &args[slots[i]];
    arg->l = add_ref_locked(c, arg->l, H_LOCAL);
    failures += arg->l == NULL;
  }
  pthread_mutex_unlock(&handles_lock);

  /* Exception delivery can reenter the VM. Successful tokens remain owned by
     this frame and are retired even when marshalling prevents Guest entry. */
  for (int i = 0; i < failures; i++) {
    handle_error(c, FB_FAILURE_MEMORY,
                 "Cannot allocate bridge reference token");
  }
}

/* Keep an ID usable for identity/reflection even if its descriptor cannot
   be marshalled. Decoding such an ID reports the error at invocation. */
static struct method_parameters *method_parameters_create(
    const struct gw_jni_plan *plan) {
  unsigned count = plan->result ? plan->count : 0;
  struct method_parameters *params = malloc(sizeof *params + count);
  if (params) {
    params->count = plan->result ? (int)count : -1;
    memcpy(params->types, plan->types, count);
  }
  return params;
}

/* The declaring-class comparison must keep the weak token alive against a
   concurrent sweep. Only the indexed identity check runs under this lock. */
static jobject find_id_locked(JNIEnv *env, void *value, int kind,
                              jclass clazz) {
  uint64_t candidate;
  for (size_t i = 0; (candidate = gw_slot_index_candidate(handles, kind,
                                                          (uintptr_t)value, i));
       i++) {
    struct handle *h = gw_slot_get(handles, candidate);
    if ((*env)->IsSameObject(env, h->clazz, clazz)) {
      return (jobject)(uintptr_t)candidate;
    }
  }
  return NULL;
}

static jobject lookup_id(JNIEnv *env, void *value, int kind, jclass clazz,
                         uint64_t *revision) {
  pthread_mutex_lock(&handles_lock);
  jobject token = find_id_locked(env, value, kind, clazz);
  if (revision) {
    *revision = id_revision;
  }
  pthread_mutex_unlock(&handles_lock);
  return token;
}

jobject fh_cached_id(struct host_context *c, void *value, int kind,
                     const char *sig, jclass clazz) {
  if (!value || !clazz ||
      (sig &&
       strnlen(sig, GW_JNI_DESCRIPTOR_MAX + 1) > GW_JNI_DESCRIPTOR_MAX)) {
    return NULL;
  }
  return lookup_id(c->env, value, kind, clazz, NULL);
}

static int prepare_id(JNIEnv *env, const struct gw_jni_plan *plan, jclass clazz,
                      struct gw_id_metadata *metadata) {
  metadata->clazz = (*env)->NewWeakGlobalRef(env, clazz);
  if (!metadata->clazz) {
    return 0;
  }
  if (plan) {
    metadata->parameters = method_parameters_create(plan);
    return metadata->parameters != NULL;
  }
  return 1;
}

/* Another carrier may have interned the same ID during unlocked preparation.
   Transfer ownership of metadata only when publishing a new token. */
static int publish_id(JNIEnv *env, void *value, int kind, jclass clazz,
                      uint64_t revision, const struct gw_id_metadata *metadata,
                      jobject *result) {
  pthread_mutex_lock(&handles_lock);
  *result = revision == id_revision && revision != UINT64_MAX
                ? NULL
                : find_id_locked(env, value, kind, clazz);
  int published = 0;
  if (!*result) {
    uint64_t token;
    struct handle *h = insert_handle(-1, 0, &token);
    if (h && gw_slot_index_insert(handles, token, kind, (uintptr_t)value)) {
      *h = (struct handle){.value = value,
                           .kind = kind,
                           .owner = -1,
                           .clazz = metadata->clazz,
                           .parameters = metadata->parameters};
      *result = (jobject)(uintptr_t)token;
      published = 1;
      if (id_revision != UINT64_MAX) {
        id_revision++;
      }
      atomic_fetch_add(&gw_host_bridge->id_cache_weak, 1);
    } else if (h) {
      gw_slot_erase(handles, token);
    }
  }
  pthread_mutex_unlock(&handles_lock);
  return published;
}

static void discard_id_metadata(JNIEnv *env, struct gw_id_metadata *metadata) {
  if (metadata->clazz) {
    (*env)->DeleteWeakGlobalRef(env, metadata->clazz);
  }
  free(metadata->parameters);
}

static const struct gw_id_ops id_ops = {
    .lookup = lookup_id,
    .prepare = prepare_id,
    .publish = publish_id,
    .discard = discard_id_metadata,
};

static jobject intern_id(struct host_context *c, void *value, int kind,
                         const struct gw_jni_plan *plan, jclass clazz) {
  jobject token = gw_id_intern(c->env, value, kind, plan, clazz, &id_ops);
  if (!token) {
    handle_error(c, FB_FAILURE_MEMORY, "Cannot allocate bridge ID token");
  }
  return token;
}

jobject fh_add_id(struct host_context *c, void *value, int kind,
                  const char *sig, jclass clazz) {
  if (!value || !clazz) {
    return NULL;
  }
  if (kind != H_METHOD && kind != H_FIELD) {
    handle_error(c, FB_FAILURE_ARGUMENT, "Invalid bridge ID kind");
    return NULL;
  }
  struct gw_jni_plan plan;
  int status = GW_JNI_VALID;
  int has_plan = kind == H_METHOD && sig && *sig;
  if (has_plan) {
    status = gw_jni_parse(sig, &plan);
    if (status == GW_JNI_INVALID) {
      plan.result = 0;
    }
  } else if (sig &&
             strnlen(sig, GW_JNI_DESCRIPTOR_MAX + 1) > GW_JNI_DESCRIPTOR_MAX) {
    status = GW_JNI_CAPACITY;
  }
  if (status == GW_JNI_CAPACITY) {
    handle_error(c, FB_FAILURE_ARGUMENT,
                 "Guest JNI descriptor exceeds VM limits");
    return NULL;
  }

  return intern_id(c, value, kind, has_plan ? &plan : NULL, clazz);
}

/* Drop ID-cache entries whose declaring class was collected — a cleared
   jweak compares SameObject to NULL — or, with all=1, every entry
   (shutdown). Runs on a thread with a live JNIEnv. */
void sweep_ids(JNIEnv *env, int all) {
  pthread_mutex_lock(&handles_lock);

  int fields_invalidated = 0;
  int methods_invalidated = 0;
  size_t position = 0;
  uint64_t token;
  while ((token = gw_slot_index_at(handles, position))) {
    struct handle *h = gw_slot_get(handles, token);
    if (h && h->kind >= H_METHOD &&
        (all || (*env)->IsSameObject(env, h->clazz, NULL))) {
      if (h->kind == H_FIELD && !fields_invalidated) {
        bump_epoch(&field_epoch);
        fields_invalidated = 1;
      } else if (h->kind == H_METHOD && !methods_invalidated) {
        bump_epoch(&method_epoch);
        methods_invalidated = 1;
      }
      (*env)->DeleteWeakGlobalRef(env, h->clazz);
      free(h->parameters);
      gw_slot_erase(handles, token);
      atomic_fetch_sub(&gw_host_bridge->id_cache_weak, 1);
    } else {
      position++;
    }
  }
  if (all && gw_slot_destroy(handles)) {
    handles = NULL;
  }

  pthread_mutex_unlock(&handles_lock);
}

/* Reflection bridge to BridgeTypes.declaringClass; NULL means a pending
   exception, which the caller must observe before using JNI again. */
jclass fh_declaring_class(struct host_context *c, jobject member) {
  JNIEnv *env = c->env;
  jclass cls = (jclass)(*env)->CallStaticObjectMethod(
      env, gw_host_helper_class, gw_host_declaring_method, member);
  if ((*env)->ExceptionCheck(env)) {
    return NULL;
  }
  return cls;
}

static void invalid_reference(struct host_context *c) {
  handle_error(c, FB_FAILURE_STATE, "Stale or foreign JNI reference token");
}

jobject fh_ref(struct host_context *c, jobject token) {
  if (!token) {
    return NULL;
  }

#if GW_ENTRY_LOCAL_REFERENCES
  if (gw_entry_ref_tagged(token)) {
    struct entry_local_frame *frame = carrier_frame(c);
    jobject value = gw_entry_ref_fast_resolve(frame, token);
    if (__builtin_expect(value != NULL, 1)) {
      return value;
    }
    value = gw_entry_refs_get(frame, token);
    if (value) {
      return value;
    }

    invalid_reference(c);
    return NULL;
  }
#endif

  struct ref_cache_entry *entry = NULL;
  if (c) {
    uint64_t epoch = atomic_load_explicit(&ref_epoch, memory_order_acquire);
    if (epoch != UINT64_MAX && epoch != c->ref_cache_epoch) {
      memset(c->ref_cache, 0, sizeof c->ref_cache);
      c->ref_cache_epoch = epoch;
    }
    if (epoch != UINT64_MAX) {
      entry = &c->ref_cache[token_cache_index(token, GW_REF_CACHE_SLOTS)];
      if (entry->value && entry->token == token) {
        return entry->value;
      }
    }
  }

  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(token);
  jobject value = NULL;
  if (h && h->kind <= H_WEAK && (h->kind != H_LOCAL || h->owner == c->id)) {
    value = h->value;
    if (entry && h->kind != H_LOCAL &&
        c->ref_cache_epoch ==
            atomic_load_explicit(&ref_epoch, memory_order_relaxed)) {
      *entry = (struct ref_cache_entry){token, value};
    }
  }
  pthread_mutex_unlock(&handles_lock);

  if (!value) {
    invalid_reference(c);
  }
  return value;
}

static void cache_method(struct method_cache_entry *entry, jobject token,
                         jmethodID mid,
                         const struct method_parameters *params) {
  int count = params ? params->count : -1;
  entry->token = token;
  entry->value = mid;
  entry->primitive_only = 0;
  if (count < 0 || count > GW_METHOD_CACHE_MAX_ARGS) {
    entry->count = -2; /* Valid methodID, parameter list too wide/invalid. */
    return;
  }
  entry->count = count;
  if (count) {
    memcpy(entry->types, params->types, (size_t)count);
  }
  entry->primitive_only = !memchr(entry->types, 'L', (size_t)count);
}

/* Only primitive arguments may be passed to the VM without translating
   Guest reference tokens. A miss goes through the ordinary decoder. */
jmethodID fh_cached_primitive_method(struct host_context *c, jobject token,
                                     const jvalue *args) {
  uint64_t epoch = atomic_load_explicit(&method_epoch, memory_order_acquire);
  if (epoch == UINT64_MAX || epoch != c->method_cache_epoch) {
    return NULL;
  }
  const struct method_cache_entry *entry =
      &c->method_cache[token_cache_index(token, GW_METHOD_CACHE_SLOTS)];
  return entry->token == token && entry->primitive_only &&
                 (args || !entry->count)
             ? entry->value
             : NULL;
}

/* Token -> interned method/field pointer, requiring the exact kind; a
   mismatched or stale token yields NULL plus an error count. */
void *fh_id(struct host_context *c, jobject t, int kind) {
  struct field_cache_entry *field_entry = NULL;
  struct method_cache_entry *method_entry = NULL;
  if (c && kind == H_FIELD) {
    uint64_t epoch = atomic_load_explicit(&field_epoch, memory_order_acquire);
    size_t index = token_cache_index(t, GW_FIELD_CACHE_SLOTS);

    /* Only the calling carrier owns this cache. Never retain pointers into
       the slot store or weak references across a class sweep. */
    if (epoch != UINT64_MAX && epoch != c->field_cache_epoch) {
      memset(c->field_cache, 0, sizeof c->field_cache);
      c->field_cache_epoch = epoch;
    }
    if (epoch != UINT64_MAX) {
      field_entry = &c->field_cache[index];
      if (field_entry->value && field_entry->token == t) {
        return field_entry->value;
      }
    }
  } else if (c && kind == H_METHOD) {
    uint64_t epoch = atomic_load_explicit(&method_epoch, memory_order_acquire);
    size_t index = token_cache_index(t, GW_METHOD_CACHE_SLOTS);
    if (epoch != UINT64_MAX && epoch != c->method_cache_epoch) {
      memset(c->method_cache, 0, sizeof c->method_cache);
      c->method_cache_epoch = epoch;
    }
    if (epoch != UINT64_MAX) {
      method_entry = &c->method_cache[index];
      if (method_entry->value && method_entry->token == t) {
        return method_entry->value;
      }
    }
  }

  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(t);
  void *v = h && h->kind == kind ? h->value : NULL;
  if (field_entry && v &&
      c->field_cache_epoch ==
          atomic_load_explicit(&field_epoch, memory_order_relaxed)) {
    *field_entry = (struct field_cache_entry){t, v};
  } else if (method_entry && v &&
             c->method_cache_epoch ==
                 atomic_load_explicit(&method_epoch, memory_order_relaxed)) {
    cache_method(method_entry, t, (jmethodID)v, h->parameters);
  }
  pthread_mutex_unlock(&handles_lock);

  if (!v) {
    handle_error(c, FB_FAILURE_STATE, "Stale or mismatched JNI ID token");
  }
  return v;
}

/* Erasing swaps the last owner index into the removed position; no linked
   list traversal or allocation is needed to retire a local. */
static void retire_handle(struct handle *h, uint64_t token) {
  if (h->kind == H_GLOBAL || h->kind == H_WEAK) {
    bump_epoch(&ref_epoch);
  }
  adjust_count(h->kind, -1);
  gw_slot_erase(handles, token);
}

void fh_drop_token(jobject token) {
  if (!token) {
    return;
  }
#if GW_ENTRY_LOCAL_REFERENCES
  if (gw_entry_ref_tagged(token)) {
    if (!gw_entry_refs_remove(carrier_frame(gw_host_current), token)) {
      handle_error(NULL, FB_FAILURE_STATE,
                   "Stale or invalid JNI reference release");
      return;
    }
#ifdef GW_TEST_LOCAL_REF_COUNTS
    adjust_count(H_LOCAL, -1);
#endif
    return;
  }
#endif

  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(token);
  if (h && h->kind <= H_WEAK) {
    retire_handle(h, (uint64_t)(uintptr_t)token);
  } else {
    handle_error(NULL, FB_FAILURE_STATE,
                 "Stale or invalid JNI reference release");
  }
  pthread_mutex_unlock(&handles_lock);
}

/* The store groups local tokens by owner and frame. Explicit deletion from
   an outer frame never moves an inner token into that frame. */
void fh_drop_locals(struct host_context *c, int level) {
#if GW_ENTRY_LOCAL_REFERENCES
  if (carrier_frame(c)) {
    unsigned retired;
    int needs_table = gw_entry_refs_retire(&c->entry_ref, level, &retired);
#ifdef GW_TEST_LOCAL_REF_COUNTS
    if (retired && gw_host_bridge) {
      atomic_fetch_sub(&gw_host_bridge->live_local, retired);
    }
#endif
    if (!needs_table) {
      return;
    }
  }
#endif

  pthread_mutex_lock(&handles_lock);
  uint64_t token;
  struct handle *h;

  while ((h = gw_slot_last_owned(handles, c->id, level, &token))) {
    retire_handle(h, token);
  }
  pthread_mutex_unlock(&handles_lock);
}

/* Parse while the VM's UTF bytes are borrowed, then release the Java
   resources before publishing the method ID or reporting a bridge error. */
jobject fh_add_reflected_method(struct host_context *c, jmethodID value,
                                jobject member, jclass owner) {
  JNIEnv *env = c->env;
  jstring text = (jstring)(*env)->CallStaticObjectMethod(
      env, gw_host_helper_class, gw_host_describe_method, member);
  if (!text) {
    return NULL;
  }

  int status = GW_JNI_INVALID;
  struct gw_jni_plan plan;
  if (!(*env)->ExceptionCheck(env)) {
    const char *sig = (*env)->GetStringUTFChars(env, text, NULL);
    if (sig) {
      status = gw_jni_parse(sig, &plan);
      (*env)->ReleaseStringUTFChars(env, text, sig);
    }
  }
  (*env)->DeleteLocalRef(env, text);

  if (status == GW_JNI_CAPACITY) {
    handle_error(c, FB_FAILURE_ARGUMENT,
                 "Guest JNI descriptor exceeds VM limits");
    return NULL;
  }
  if (status != GW_JNI_VALID) {
    return NULL;
  }
  return intern_id(c, value, H_METHOD, &plan, owner);
}

/* Decode call arguments for a method token. Variant 'A' reads a prepared
   jvalue array; otherwise a va_list is widened per the stored parameter types
   (JNI promotes sub-int and float arguments). Object arguments arrive as
   tokens and are resolved after the arguments are copied. Returns 0 when the
   handle is not a method, its descriptor cannot be marshalled, or required args
   are absent. */
static jmethodID decode_method_impl(struct host_context *c, jobject id,
                                    jobject raw, char variant, jvalue *out) {
  char types[FB_ARGS];
  jmethodID mid = NULL;
  int n = -1;
  struct method_cache_entry *method_entry = NULL;

  if (c) {
    uint64_t epoch = atomic_load_explicit(&method_epoch, memory_order_acquire);
    if (epoch != UINT64_MAX && epoch != c->method_cache_epoch) {
      memset(c->method_cache, 0, sizeof c->method_cache);
      c->method_cache_epoch = epoch;
    }
    if (epoch != UINT64_MAX) {
      method_entry =
          &c->method_cache[token_cache_index(id, GW_METHOD_CACHE_SLOTS)];
      if (method_entry->value && method_entry->token == id &&
          method_entry->count >= 0) {
        mid = method_entry->value;
        n = method_entry->count;
        if (n > 0) {
          memcpy(types, method_entry->types, (size_t)n);
        }
      }
    }
  }

  if (!mid) {
    pthread_mutex_lock(&handles_lock);
    struct handle *h = get_handle(id);
    if (h && h->kind == H_METHOD && h->parameters) {
      mid = (jmethodID)h->value;
      n = h->parameters->count;
      if (n > 0) {
        /* A class sweep may release the ID as soon as the lock is dropped. */
        memcpy(types, h->parameters->types, (size_t)n);
      }
      if (method_entry && n >= 0 && n <= GW_METHOD_CACHE_MAX_ARGS &&
          c->method_cache_epoch ==
              atomic_load_explicit(&method_epoch, memory_order_relaxed)) {
        cache_method(method_entry, id, mid, h->parameters);
      }
    }
    pthread_mutex_unlock(&handles_lock);
  }

  if (n < 0 || !mid) {
    handle_error(c, FB_FAILURE_ARGUMENT, "Invalid method token or descriptor");
    return NULL;
  }

  if (variant == 'A') {
    if (n && !raw) {
      handle_error(c, FB_FAILURE_ARGUMENT, "Missing JNI argument array");
      return NULL;
    }
    if (n) {
      memcpy(out, raw, (size_t)n * sizeof *out);
    }
  } else {
    if (!raw) {
      handle_error(c, FB_FAILURE_ARGUMENT, "Missing JNI varargs");
      return NULL;
    }
    va_list va;
    va_copy(va, *(va_list *)raw);

    for (int i = 0; i < n; i++) {
      out[i] = (jvalue){0};
      switch (types[i]) {
        case 'Z':
          out[i].z = (jboolean)va_arg(va, int);
          break;
        case 'B':
          out[i].b = (jbyte)va_arg(va, int);
          break;
        case 'C':
          out[i].c = (jchar)va_arg(va, int);
          break;
        case 'S':
          out[i].s = (jshort)va_arg(va, int);
          break;
        case 'I':
          out[i].i = va_arg(va, jint);
          break;
        case 'J':
          out[i].j = va_arg(va, jlong);
          break;
        case 'F':
          out[i].f = (jfloat)va_arg(va, double);
          break;
        case 'D':
          out[i].d = va_arg(va, double);
          break;
        default:
          out[i].l = va_arg(va, jobject);
          break;
      }
    }
    va_end(va);
  }

  int first = 0;
  while (first < n && (types[first] != 'L' || !out[first].l)) {
    first++;
  }
  if (first < n) {
    int invalid = 0;
#if GW_ENTRY_LOCAL_REFERENCES
    int shared[FB_ARGS];
    int count =
        gw_entry_refs_resolve_args(carrier_frame(c), out + first, types + first,
                                   n - first, shared, &invalid);
    if (count) {
      for (int i = 0; i < count; i++) {
        jvalue *arg = &out[first + shared[i]];
        arg->l = fh_ref(c, arg->l);
      }
    }
#else
    for (int i = first; i < n; i++) {
      if (types[i] == 'L' && out[i].l) {
        out[i].l = fh_ref(c, out[i].l);
      }
    }
#endif

    /* Throwing may reenter the VM. Report failures after any shared access. */
    for (int failure = 0; failure < invalid; failure++) {
      invalid_reference(c);
    }
  }
  return c->marshal_error ? NULL : mid;
}

int fh_decode(struct host_context *c, jobject id, jobject raw, char variant,
              jvalue *out) {
  return decode_method_impl(c, id, raw, variant, out) != NULL;
}

jmethodID fh_decode_method(struct host_context *c, jobject id, jobject raw,
                           char variant, jvalue *out) {
  return decode_method_impl(c, id, raw, variant, out);
}
