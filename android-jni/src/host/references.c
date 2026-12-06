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
static _Atomic uint64_t field_epoch;
static uint64_t id_revision; /* Protected by handles_lock. */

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
    atomic_fetch_add(&gw_host_bridge->live_local, delta);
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
/* The Zig store's last complete chunk ends at index+1 0xffffffc0. Use
 * 32 of the remaining low words for entry-local tokens. Each Host thread
 * reserves epochs in blocks. Epochs survive context recycling and never wrap.
 */
#define ENTRY_TAG UINT32_C(0xffffffe0)
#define ENTRY_LIMIT (UINT64_C(1) << 37)
#define ENTRY_LEASE UINT64_C(4096)
#define ENTRY_ARGS (FB_INLINE_ARGS + 1)
#define CALLBACK_MASK ((1u << GW_ENTRY_CALLBACK_REFS) - 1)
_Static_assert(ENTRY_LIMIT % ENTRY_LEASE == 0, "Whole entry token leases");
_Static_assert(ENTRY_ARGS <= ENTRY_LEASE, "One lease covers a native entry");

static _Atomic uint64_t entry_epoch;
static _Thread_local uint64_t entry_next, entry_end;

static inline int is_entry_ref(jobject token) {
  return (uint32_t)(uintptr_t)token >= ENTRY_TAG;
}

static uint64_t reserve_entry_epochs(unsigned count) {
  if (entry_end - entry_next < count) {
    uint64_t first = atomic_load_explicit(&entry_epoch, memory_order_relaxed);
    do {
      if (first >= ENTRY_LIMIT) {
        return ENTRY_LIMIT;
      }
    } while (!atomic_compare_exchange_weak_explicit(
        &entry_epoch, &first, first + ENTRY_LEASE, memory_order_relaxed,
        memory_order_relaxed));
    entry_next = first;
    entry_end = first + ENTRY_LEASE;
  }

  uint64_t first = entry_next;
  entry_next += count;
  return first;
}

static jobject entry_token(uint64_t epoch) {
  return (jobject)(uintptr_t)(((epoch >> 5) << 32) |
                              (ENTRY_TAG | (uint32_t)(epoch & 31)));
}

int fh_add_entry_refs(struct host_context *c, struct entry_local_frame *frame,
                      jvalue *args, const int *slots, int count) {
  uint64_t first = reserve_entry_epochs((unsigned)count);
  if (first == ENTRY_LIMIT) {
    return 0;
  }

  frame->previous = c->entry_ref;
  frame->first_epoch = first;
  frame->count = frame->live = (unsigned)count;
  frame->level = c->local_depth;
  frame->has_table_refs = 0;
  frame->callback_live = 0;
  for (int i = 0; i < count; i++) {
    jvalue *arg = &args[slots[i]];
    frame->references[i] = arg->l;
    arg->l = entry_token(first + (unsigned)i);
  }

  c->entry_ref = frame;
  adjust_count(H_LOCAL, count);
  return 1;
}

static struct entry_local_frame *find_entry_ref(struct host_context *c,
                                                jobject token,
                                                unsigned *index) {
  if (!c || c != gw_host_current) {
    return NULL;
  }

  uint64_t word = (uintptr_t)token;
  uint64_t epoch = ((word >> 32) << 5) | (word & 31);
  for (struct entry_local_frame *frame = c->entry_ref; frame;
       frame = frame->previous) {
    uint64_t offset = epoch - frame->first_epoch;
    if (offset < frame->count) {
      *index = (unsigned)offset;
      return frame;
    }

    for (unsigned live = frame->callback_live; live; live &= live - 1) {
      unsigned slot = (unsigned)__builtin_ctz(live);
      if (frame->callback_epochs[slot] == epoch) {
        *index = ENTRY_ARGS + slot;
        return frame;
      }
    }
  }
  return NULL;
}

static jobject resolve_entry_ref(struct host_context *c, jobject token) {
  unsigned index;
  struct entry_local_frame *frame = find_entry_ref(c, token, &index);
  return frame ? frame->references[index] : NULL;
}

/* The VM owns the local reference. Its token belongs to the calling carrier
   and expires on deletion, a Guest PopLocalFrame, or the native return. */
static jobject add_frame_local(struct host_context *c, jobject value) {
  struct entry_local_frame *frame = c == gw_host_current ? c->entry_ref : NULL;
  if (!frame) {
    return NULL;
  }

  unsigned available = CALLBACK_MASK & ~frame->callback_live;
  if (available) {
    uint64_t epoch = reserve_entry_epochs(1);
    if (epoch != ENTRY_LIMIT) {
      unsigned slot = (unsigned)__builtin_ctz(available);
      frame->callback_epochs[slot] = epoch;
      frame->callback_levels[slot] = c->local_depth;
      frame->references[ENTRY_ARGS + slot] = value;
      frame->callback_live |= 1u << slot;
      frame->live++;
      adjust_count(H_LOCAL, 1);
      return entry_token(epoch);
    }
  }

  frame->has_table_refs = 1;
  return NULL;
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
  if (c->entry_ref) {
    c->entry_ref->has_table_refs = 1;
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
  size_t position = 0;
  uint64_t token;
  while ((token = gw_slot_index_at(handles, position))) {
    struct handle *h = gw_slot_get(handles, token);
    if (h && h->kind >= H_METHOD &&
        (all || (*env)->IsSameObject(env, h->clazz, NULL))) {
      if (h->kind == H_FIELD && !fields_invalidated) {
        uint64_t epoch =
            atomic_load_explicit(&field_epoch, memory_order_relaxed);
        if (epoch != UINT64_MAX) {
          atomic_store_explicit(&field_epoch, epoch + 1, memory_order_release);
        }
        fields_invalidated = 1;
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

/* Called with handles_lock held. A local belongs to one context; global and
   weak tokens can be used by any context. */
static jobject resolve_ref_locked(struct host_context *c, jobject token) {
#if GW_ENTRY_LOCAL_REFERENCES
  if (is_entry_ref(token)) {
    return resolve_entry_ref(c, token);
  }
#endif

  struct handle *h = get_handle(token);
  if (!h || h->kind > H_WEAK || (h->kind == H_LOCAL && h->owner != c->id)) {
    return NULL;
  }
  return h->value;
}

static void invalid_reference(struct host_context *c) {
  handle_error(c, FB_FAILURE_STATE, "Stale or foreign JNI reference token");
}

jobject fh_ref(struct host_context *c, jobject token) {
  if (!token) {
    return NULL;
  }

#if GW_ENTRY_LOCAL_REFERENCES
  if (is_entry_ref(token)) {
    jobject value = resolve_entry_ref(c, token);
    if (value) {
      return value;
    }

    invalid_reference(c);
    return NULL;
  }
#endif

  pthread_mutex_lock(&handles_lock);
  jobject value = resolve_ref_locked(c, token);
  pthread_mutex_unlock(&handles_lock);

  if (!value) {
    invalid_reference(c);
  }
  return value;
}

/* Token -> interned method/field pointer, requiring the exact kind; a
   mismatched or stale token yields NULL plus an error count. */
void *fh_id(struct host_context *c, jobject t, int kind) {
  struct field_cache_entry *entry = NULL;
  if (c && kind == H_FIELD) {
    uint64_t epoch = atomic_load_explicit(&field_epoch, memory_order_acquire);
    size_t index = (uintptr_t)t % GW_FIELD_CACHE_SLOTS;

    /* Only the calling carrier owns this cache. Never retain pointers into
       the slot store or weak references across a class sweep. */
    if (epoch != UINT64_MAX && epoch != c->field_cache_epoch) {
      memset(c->field_cache, 0, sizeof c->field_cache);
      c->field_cache_epoch = epoch;
    }
    if (epoch != UINT64_MAX) {
      entry = &c->field_cache[index];
      if (entry->value && entry->token == t) {
        return entry->value;
      }
    }
  }

  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(t);
  void *v = h && h->kind == kind ? h->value : NULL;
  if (entry && v &&
      c->field_cache_epoch ==
          atomic_load_explicit(&field_epoch, memory_order_relaxed)) {
    *entry = (struct field_cache_entry){t, v};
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
  adjust_count(h->kind, -1);
  gw_slot_erase(handles, token);
}

void fh_drop_token(jobject token) {
  if (!token) {
    return;
  }
#if GW_ENTRY_LOCAL_REFERENCES
  if (is_entry_ref(token)) {
    unsigned index;
    struct entry_local_frame *frame =
        find_entry_ref(gw_host_current, token, &index);
    if (frame && frame->references[index]) {
      frame->references[index] = NULL;
      if (index >= ENTRY_ARGS) {
        frame->callback_live &= ~(1u << (index - ENTRY_ARGS));
      }
      frame->live--;
      adjust_count(H_LOCAL, -1);
    } else {
      handle_error(NULL, FB_FAILURE_STATE,
                   "Stale or invalid JNI reference release");
    }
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

#if GW_ENTRY_LOCAL_REFERENCES
/* Return true when the retired range was wholly covered by carrier frames
   and none fell back to the shared table. */
static int drop_frame_locals(struct host_context *c, int level) {
  struct entry_local_frame *frame = c->entry_ref;
  int retired = 0, table_refs = 0, covered = 0;

  while (frame && frame->level >= level) {
    retired += (int)frame->live;
    table_refs |= frame->has_table_refs;
    covered = frame->level == level;
    frame = frame->previous;
  }
  c->entry_ref = frame;

  /* A Guest frame can be popped without returning from the native entry.
     Retire its callback results while retaining the outer locals. */
  if (!covered && frame) {
    unsigned expired = 0;
    for (unsigned live = frame->callback_live; live; live &= live - 1) {
      unsigned slot = (unsigned)__builtin_ctz(live);
      if (frame->callback_levels[slot] >= level) {
        expired |= 1u << slot;
      }
    }
    frame->callback_live &= ~expired;
    int count = __builtin_popcount(expired);
    frame->live -= (unsigned)count;
    retired += count;
    table_refs |= frame->has_table_refs;
    covered = 1;
  }

  if (retired) {
    adjust_count(H_LOCAL, -retired);
  }
  return covered && !table_refs;
}
#endif

/* The store groups local tokens by owner and frame. Explicit deletion from
   an outer frame never moves an inner token into that frame. */
void fh_drop_locals(struct host_context *c, int level) {
#if GW_ENTRY_LOCAL_REFERENCES
  if (c->entry_ref && drop_frame_locals(c, level)) {
    return;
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
int fh_decode(struct host_context *c, jobject id, jobject raw, char variant,
              jvalue *out) {
  char types[FB_ARGS];
  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(id);
  int n = h && h->kind == H_METHOD && h->parameters ? h->parameters->count : -1;
  if (n > 0) {
    /* A class sweep may release the ID as soon as the lock is dropped. */
    memcpy(types, h->parameters->types, n);
  }
  pthread_mutex_unlock(&handles_lock);

  if (n < 0) {
    handle_error(c, FB_FAILURE_ARGUMENT, "Invalid method token or descriptor");
    return 0;
  }

  if (variant == 'A') {
    if (n && !raw) {
      handle_error(c, FB_FAILURE_ARGUMENT, "Missing JNI argument array");
      return 0;
    }
    if (n) {
      memcpy(out, raw, n * sizeof *out);
    }
  } else {
    if (!raw) {
      handle_error(c, FB_FAILURE_ARGUMENT, "Missing JNI varargs");
      return 0;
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
    /* Only private argument storage is accessed under the lock. Throwing a
       JNI exception may reenter the VM, so report failures after unlock. */
    int invalid = 0;
    pthread_mutex_lock(&handles_lock);
    for (int i = first; i < n; i++) {
      if (types[i] == 'L' && out[i].l) {
        out[i].l = resolve_ref_locked(c, out[i].l);
        invalid += !out[i].l;
      }
    }
    pthread_mutex_unlock(&handles_lock);

    for (int failure = 0; failure < invalid; failure++) {
      invalid_reference(c);
    }
  }
  return !c->marshal_error;
}
