#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include "host_internal.h"
#include "jni_signature.h"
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
_Static_assert(ENTRY_LIMIT % ENTRY_LEASE == 0, "Whole entry token leases");

static _Atomic uint64_t entry_epoch;
static _Thread_local uint64_t entry_next, entry_end;

static inline int is_entry_ref(jobject token) {
  return (uint32_t)(uintptr_t)token >= ENTRY_TAG;
}

static uint64_t entry_token(void) {
  if (entry_next == entry_end) {
    uint64_t first = atomic_load_explicit(&entry_epoch, memory_order_relaxed);
    do {
      if (first >= ENTRY_LIMIT) {
        return 0;
      }
    } while (!atomic_compare_exchange_weak_explicit(
        &entry_epoch, &first, first + ENTRY_LEASE, memory_order_relaxed,
        memory_order_relaxed));
    entry_next = first;
    entry_end = first + ENTRY_LEASE;
  }

  uint64_t epoch = entry_next++;
  return ((epoch >> 5) << 32) | (ENTRY_TAG | (uint32_t)(epoch & 31));
}

jobject fh_add_entry_ref(struct host_context *c, jobject value,
                         struct entry_local_ref *slot) {
  uint64_t token = entry_token();
  if (!token) {
    return fh_add_ref(c, value, H_LOCAL);
  }

  *slot = (struct entry_local_ref){.previous = c->entry_ref,
                                   .token = (jobject)(uintptr_t)token,
                                   .reference = value,
                                   .level = c->local_depth};
  c->entry_ref = slot;
  adjust_count(H_LOCAL, 1);
  return slot->token;
}

static struct entry_local_ref *find_entry_ref(struct host_context *c,
                                              jobject token) {
  if (!c || c != gw_host_current) {
    return NULL;
  }

  for (struct entry_local_ref *slot = c->entry_ref; slot;
       slot = slot->previous) {
    if (slot->token == token) {
      return slot;
    }
  }
  return NULL;
}

static void retire_entry_ref(struct entry_local_ref *slot) {
  if (slot->reference) {
    slot->reference = NULL;
    adjust_count(H_LOCAL, -1);
  }
}

/* Only new locals returned by reverse JNI can extend an entry's ownership.
 * Ordinary entry arguments already retire through their own call frame. */
void fh_note_entry_local(struct host_context *c) {
  struct entry_local_ref *slot = c->entry_ref;
  while (slot && slot->level > c->local_depth) {
    slot = slot->previous;
  }
  if (slot) {
    slot->has_table_refs = 1;
  }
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
static struct method_parameters *method_parameters_create(const char *sig) {
  char types[FB_ARGS], ret;
  int count = 0;
  int valid = sig_types(sig, types, &count, &ret);
  struct method_parameters *params = malloc(sizeof *params + count);
  if (params) {
    params->count = valid ? count : -1;
    memcpy(params->types, types, count);
  }
  return params;
}

/* Intern a method/field ID keyed by (kind, value, same declaring class).
   Interned entries carry owner -1 and no frame level: they are not tied to
   any local frame and stay valid until the class is collected (sweep_ids)
   or the bridge shuts down. */
jobject fh_add_id(struct host_context *c, void *value, int kind,
                  const char *sig, jclass clazz) {
  if (!value || !clazz) {
    return NULL;
  }
  JNIEnv *env = c->env;
  pthread_mutex_lock(&handles_lock);

  if ((kind != H_METHOD && kind != H_FIELD) ||
      (sig && strnlen(sig, FB_SIG) >= FB_SIG)) {
    pthread_mutex_unlock(&handles_lock);
    handle_error(c, FB_FAILURE_ARGUMENT,
                 "Invalid bridge ID kind or descriptor");
    return NULL;
  }
  uint64_t candidate;
  for (size_t i = 0; (candidate = gw_slot_index_candidate(handles, kind,
                                                          (uintptr_t)value, i));
       i++) {
    struct handle *h = gw_slot_get(handles, candidate);
    if ((*env)->IsSameObject(env, h->clazz, clazz)) {
      pthread_mutex_unlock(&handles_lock);
      return (jobject)(uintptr_t)candidate;
    }
  }

  jweak weak = (*env)->NewWeakGlobalRef(env, clazz);
  if (!weak) {
    pthread_mutex_unlock(&handles_lock);
    handle_error(c, FB_FAILURE_MEMORY, "Cannot retain declaring class");
    return NULL;
  }
  /* Prepare arguments once, on an intern miss. Field IDs only need the
     weak declaring class. */
  int needs_parameters = kind == H_METHOD && sig && sig[0];
  struct method_parameters *params =
      needs_parameters ? method_parameters_create(sig) : NULL;
  uint64_t token = 0;
  struct handle *h = NULL;
  if (!needs_parameters || params) {
    h = insert_handle(-1, 0, &token);
  }

  if (h && gw_slot_index_insert(handles, token, kind, (uintptr_t)value)) {
    h->value = value;
    h->kind = kind;
    h->owner = -1;
    h->clazz = weak;
    h->parameters = params;
    atomic_fetch_add(&gw_host_bridge->id_cache_weak, 1);
  } else {
    if (h) {
      gw_slot_erase(handles, token);
    }
    free(params);
    (*env)->DeleteWeakGlobalRef(env, weak);
    token = 0;
  }
  pthread_mutex_unlock(&handles_lock);
  if (!token) {
    handle_error(c, FB_FAILURE_MEMORY, "Cannot allocate bridge ID token");
  }
  return (jobject)(uintptr_t)token;
}

/* Drop ID-cache entries whose declaring class was collected — a cleared
   jweak compares SameObject to NULL — or, with all=1, every entry
   (shutdown). Runs on a thread with a live JNIEnv. */
void sweep_ids(JNIEnv *env, int all) {
  pthread_mutex_lock(&handles_lock);

  size_t position = 0;
  uint64_t token;
  while ((token = gw_slot_index_at(handles, position))) {
    struct handle *h = gw_slot_get(handles, token);
    if (h && h->kind >= H_METHOD &&
        (all || (*env)->IsSameObject(env, h->clazz, NULL))) {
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
    struct entry_local_ref *slot = find_entry_ref(c, token);
    return slot ? slot->reference : NULL;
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
    struct entry_local_ref *slot = find_entry_ref(c, token);
    if (slot && slot->reference) {
      return slot->reference;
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
  pthread_mutex_lock(&handles_lock);
  struct handle *h = get_handle(t);
  void *v = h && h->kind == kind ? h->value : NULL;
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
    struct entry_local_ref *slot = find_entry_ref(gw_host_current, token);
    if (slot && slot->reference) {
      retire_entry_ref(slot);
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

/* The store groups local tokens by owner and frame. Explicit deletion from
   an outer frame never moves an inner token into that frame. */
void fh_drop_locals(struct host_context *c, int level) {
#if GW_ENTRY_LOCAL_REFERENCES
  struct entry_local_ref *slot = c->entry_ref;
  if (slot && slot->level >= level) {
    int table_refs = 0;
    int lowest;
    do {
      table_refs |= slot->has_table_refs;
      lowest = slot->level;
      retire_entry_ref(slot);
      slot = slot->previous;
    } while (slot && slot->level >= level);
    c->entry_ref = slot;

    /* A complete entry with no reverse-JNI locals owns no table entries
       at or above this level. Wider cleanup still visits the table. */
    if (!table_refs && lowest == level) {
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

/* Reflection bridge to BridgeTypes.describeMember. Returns a thread-local
   buffer: valid only until the next fh_describe on this thread; "" on
   failure. */
const char *fh_describe(struct host_context *c, jobject member) {
  static __thread char sig[FB_SIG];
  JNIEnv *env = c->env;
  sig[0] = 0;

  jstring text = (jstring)(*env)->CallStaticObjectMethod(
      env, gw_host_helper_class, gw_host_describe_method, member);
  if ((*env)->ExceptionCheck(env) || !text) {
    return sig;
  }

  const char *p = (*env)->GetStringUTFChars(env, text, NULL);
  if (p) {
    size_t length = strnlen(p, sizeof sig);
    if (length < sizeof sig) {
      memcpy(sig, p, length + 1);
    }
    (*env)->ReleaseStringUTFChars(env, text, p);
    if (length == sizeof sig) {
      (*env)->DeleteLocalRef(env, text);
      fh_throw(env, FB_FAILURE_ARGUMENT,
               "JNI descriptor exceeds bridge capacity");
      return sig;
    }
  }
  (*env)->DeleteLocalRef(env, text);
  return sig;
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
