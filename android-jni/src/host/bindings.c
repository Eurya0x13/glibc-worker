#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include "host_internal.h"
#include "jni_signature.h"
#include "typed_native.h"
#include "binding_table.h"
#include "forward_entry.h"
#include "slot_store.h"
#include "resource_limits.h"
#include "dlopen_backend.h"
#if GW_ENTRY_LOCAL_REFERENCES
#include "domain_runtime.h"
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal.h"
#include "domain_unwind.h"
extern int gw_domain_host_active(void);
#endif

static pthread_mutex_t bindings_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t registrations_lock = PTHREAD_MUTEX_INITIALIZER;

struct registered_class {
  uint64_t module;
  jweak clazz;
  size_t pending;
  int published, unregistering;
};

static struct gw_slot_store *registrations;

static void zero_native_result(const struct binding *binding, void *result) {
  if (result && binding->ret != 'V') {
    size_t size = binding->ret == 'F'   ? sizeof(jfloat)
                  : binding->ret == 'D' ? sizeof(jdouble)
                                        : sizeof(ffi_arg);
    memset(result, 0, size);
  }
}

static void pack_native_arguments(struct host_context *c,
                                  const struct binding *b, void **values,
                                  jvalue *args,
                                  struct entry_local_frame *entry_ref) {
  int slots[FB_ARGS + 1];
  int count = 0;
  args[0].l = *(jobject *)values[1];
  if (args[0].l) {
    slots[count++] = 0;
  }

  for (int i = 0; i < b->nargs; i++) {
    jvalue *arg = &args[i + 1];
    const void *value = values[i + 2];
    switch (b->types[i]) {
      case 'Z':
        *arg = (jvalue){.z = *(const jboolean *)value};
        break;
      case 'B':
        *arg = (jvalue){.b = *(const jbyte *)value};
        break;
      case 'C':
        *arg = (jvalue){.c = *(const jchar *)value};
        break;
      case 'S':
        *arg = (jvalue){.s = *(const jshort *)value};
        break;
      case 'I':
        *arg = (jvalue){.i = *(const jint *)value};
        break;
      case 'J':
        *arg = (jvalue){.j = *(const jlong *)value};
        break;
      case 'F':
        *arg = (jvalue){.f = *(const jfloat *)value};
        break;
      case 'D':
        *arg = (jvalue){.d = *(const jdouble *)value};
        break;
      default:
        *arg = (jvalue){.l = *(jobject const *)value};
        if (arg->l) {
          slots[count++] = i + 1;
        }
        break;
    }
  }

#if GW_ENTRY_LOCAL_REFERENCES
  if (count && entry_ref &&
      fh_add_entry_refs(c, entry_ref, args, slots, count)) {
    return;
  }
#else
  (void)entry_ref;
#endif

  if (count == 1) {
    jvalue *arg = &args[slots[0]];
    arg->l = fh_add_ref(c, arg->l, H_LOCAL);
  } else if (count > 1) {
    fh_add_local_args(c, args, slots, count);
  }
}

/* Preserve the Java exception and promote only the returned local
   reference. The caller retires the image scopes after VM cleanup. */
static void finish_native_frame(void *context, void *opaque, int depth,
                                jvalue *out, void *result) {
  struct host_context *c = context;
  const struct binding *b = opaque;
  JNIEnv *env = c->env;
  (void)(*env)->ExceptionCheck(env);
  jobject ref = b->ret == 'L' ? fh_ref(c, out->l) : NULL;
  ref = (*env)->PopLocalFrame(env, ref);
  fh_drop_locals(c, depth);

  if (b->ret == 'L') {
    out->l = ref;
  }
  if (b->ret != 'V') {
    /* libffi returns sub-word integers in a word-sized slot. */
    memcpy(result, out,
           b->ret == 'F'   ? sizeof(jfloat)
           : b->ret == 'D' ? sizeof(jdouble)
                           : sizeof(ffi_arg));
  }
}

#if !defined(GW_DOMAIN_NONLOCAL) && !GW_RPC_PROFILE
static int push_native_frame(JNIEnv *env, struct gw_forward_frame *frame) {
  struct host_context *c = fh_context(env, NULL);
  if (!c || (*env)->PushLocalFrame(env, 512) != JNI_OK) {
    return 0;
  }

  *frame = (struct gw_forward_frame){c, &c->module, &c->local_depth,
                                     &c->marshal_error};
  return 1;
}

static void invoke_native_frame(void *context, void *opaque, void **values,
                                void *locals, jvalue *out) {
  struct host_context *c = context;
  struct binding *b = opaque;
  jvalue args[FB_ARGS + 1];
  pack_native_arguments(c, b, values, args, locals);
  if (!c->marshal_error) {
    *out = fh_native_command(c, b, args);
  }
  if (c->command_error) {
    *out = (jvalue){0};
  }
}

static const struct gw_forward_entry_ops forward_entry_ops = {
    .scope_enter = gw_loader_scope_enter,
    .scope_leave = gw_loader_scope_leave,
    .push = push_native_frame,
    .invoke = invoke_native_frame,
    .pop = finish_native_frame,
};
#else
static void end_binding_call(struct binding *b, uint64_t provider) {
  uint64_t module = b->module;
  atomic_fetch_sub(&b->active, 1);
  if (provider) {
    gw_loader_scope_leave(provider);
  }
  gw_loader_scope_leave(module);
}
#endif

/* The VM trampoline holds the registration owner and, when independently
   loaded, its code provider. JNI references stay in Host-managed tokens. */
static void ffi_native(ffi_cif *cif, void *result, void **values,
                       void *opaque) {
  (void)cif;
  struct binding *b = opaque;
  JNIEnv *env = *(JNIEnv **)values[0];
  zero_native_result(b, result);
  if (gw_dlopen_is_quarantined()) {
    zero_native_result(b, result);
    if (!(*env)->ExceptionCheck(env)) {
      jclass error = (*env)->FindClass(env, "java/lang/UnsatisfiedLinkError");
      if (error) {
        (*env)->ThrowNew(env, error,
                         "Guest bridge quarantined; discard process");
        (*env)->DeleteLocalRef(env, error);
      }
    }
    return; /* Do not reserve a context or start another Guest worker. */
  }
  uint64_t provider =
      b->origin.retention == FB_CODE_INDEPENDENT ? b->origin.module : 0;
#if !defined(GW_DOMAIN_NONLOCAL) && !GW_RPC_PROFILE
  void *locals = NULL;
#if GW_ENTRY_LOCAL_REFERENCES
  struct entry_local_frame entry_ref;
  locals = b->entry_local ? &entry_ref : NULL;
#endif
  if (gw_host_forward_entry(&b->active, b->module, provider, env, b, values,
                            locals, result, &forward_entry_ops)) {
    fh_throw(env, FB_FAILURE_STATE, "Guest binding or its provider is retired");
  }
#else
  GW_RPC_SCOPE(boundary, GW_RPC_STAGE_COUNT, -1);
  GW_RPC_SCOPE(pre, GW_RPC_HOST_TRAMPOLINE_PRE, -1);

#ifdef GW_DOMAIN_NONLOCAL
  int recover = gw_domain_host_active();
  uint64_t admission_mask = recover ? gw_nonlocal_mask_block() : 0;
#endif

  atomic_fetch_add(&b->active, 1);
  int owns = gw_loader_scope_enter(b->module);
  if (!owns || (provider && !gw_loader_scope_enter(provider))) {
    if (owns) {
      end_binding_call(b, 0);
    } else {
      atomic_fetch_sub(&b->active, 1);
    }
    fh_throw(env, FB_FAILURE_STATE, "Guest binding or its provider is retired");
    GW_RPC_SCOPE_END(pre);
    GW_RPC_SCOPE_END(boundary);
#ifdef GW_DOMAIN_NONLOCAL
    if (recover) {
      gw_nonlocal_mask_restore(admission_mask);
    }
#endif
    return;
  }

  struct host_context *c = fh_context(env, NULL);
  if (!c || (*env)->PushLocalFrame(env, 512) != JNI_OK) {
    end_binding_call(b, provider);
    GW_RPC_SCOPE_END(pre);
    GW_RPC_SCOPE_END(boundary);
#ifdef GW_DOMAIN_NONLOCAL
    if (recover) {
      gw_nonlocal_mask_restore(admission_mask);
    }
#endif
    return;
  }

  uint64_t previous = c->module;
  c->module = b->module;
  int prior = c->local_depth;
  c->local_depth++;
  int previous_marshal_error = c->marshal_error;
  c->marshal_error = 0;
  /* PushLocalFrame bounds every local created while inside the guest call;
     PopLocalFrame below keeps only the returned object alive. Tokens minted
     here are tagged with local_depth so fh_drop_locals retires exactly this
     frame. */
  jvalue a[FB_ARGS + 1];
#if GW_ENTRY_LOCAL_REFERENCES
  struct entry_local_frame entry_ref;
  pack_native_arguments(c, b, values, a, b->entry_local ? &entry_ref : NULL);
#else
  pack_native_arguments(c, b, values, a, NULL);
#endif

  GW_RPC_SCOPE_END(pre);
  jvalue out = {0};
#ifdef GW_DOMAIN_NONLOCAL
  struct gw_nonlocal_scope unwind;
  int transferred = 0;
  if (recover) {
    if (sigsetjmp(unwind.landing, 0) == 0) {
      gw_nonlocal_enter(&unwind);
      GW_UNWIND_POINT(GW_UNWIND_TRAMPOLINE_READY);
      gw_nonlocal_mask_restore(admission_mask);
    } else {
      transferred = 1;
      out = (jvalue){0};
    }
  }
  if (!transferred) {
#endif
    if (!c->marshal_error) {
      out = fh_native_command(c, b, a);
    }
#ifdef GW_DOMAIN_NONLOCAL
  }
  uint64_t cleanup_mask = recover ? gw_nonlocal_mask_block() : 0;
#endif
  if (c->command_error) {
    out = (jvalue){0};
  }
  GW_RPC_SCOPE(post, GW_RPC_HOST_TRAMPOLINE_POST, -1);
  finish_native_frame(c, b, prior + 1, &out, result);
  c->local_depth = prior;
  c->marshal_error = previous_marshal_error;

  c->module = previous;
  end_binding_call(b, provider);
  GW_RPC_SCOPE_END(post);
  GW_RPC_SCOPE_END(boundary);
#ifdef GW_DOMAIN_NONLOCAL
  if (recover) {
    GW_UNWIND_POINT(GW_UNWIND_TRAMPOLINE_CLEANED);
    gw_nonlocal_leave(&unwind);
    gw_nonlocal_mask_restore(cleanup_mask);
  }
#endif
#endif
}

/* Called by the Zig Host store. The registry supplies stable,
   zero-initialized storage and publishes it only after preparation succeeds. */
int fh_binding_prepare(struct binding *b, uint64_t module, uintptr_t guest,
                       const char *sig) {
  size_t length = strnlen(sig, sizeof b->sig);
  if (length == sizeof b->sig) {
    return GW_BINDING_ARGUMENT;
  }
  if (!sig_types(sig, b->types, &b->nargs, &b->ret)) {
    return GW_BINDING_ARGUMENT;
  }

  memcpy(b->sig, sig, length + 1);

  b->guest = guest;
  b->module = module;
#ifndef GW_DOMAIN_NONLOCAL
  b->native_shape = gw_native_shape(b->nargs, b->types, b->ret);
#endif
#if GW_ENTRY_LOCAL_REFERENCES
  b->entry_local = gw_domain_borrowed();
#endif
  atomic_init(&b->active, 0);
  b->args[0] = b->args[1] = &ffi_type_pointer;
  for (int j = 0; j < b->nargs; j++) {
    b->args[j + 2] = jni_ffi_type(b->types[j]);
  }

  if (ffi_prep_cif(&b->cif, FFI_DEFAULT_ABI, b->nargs + 2, jni_ffi_type(b->ret),
                   b->args) != FFI_OK) {
    return GW_BINDING_FFI;
  }

  b->closure = ffi_closure_alloc(sizeof(ffi_closure), &b->code);
  if (!b->closure) {
    return GW_BINDING_MEMORY;
  }
  if (ffi_prep_closure_loc(b->closure, &b->cif, ffi_native, b, b->code) !=
      FFI_OK) {
    ffi_closure_free(b->closure);
    b->closure = NULL;
    return GW_BINDING_FFI;
  }

  atomic_fetch_add(&gw_host_bridge->live_closures, 1);
  return GW_BINDING_OK;
}

/* Quiescence is a caller precondition; active detects a violated contract,
   but cannot protect a VM thread about to enter a stale executable address. */
int fh_binding_retire(struct binding *b) {
  if (atomic_load(&b->active)) {
    atomic_fetch_add(&gw_host_bridge->errors, 1);
    return 0;
  }

  ffi_closure_free(b->closure);
  atomic_fetch_sub(&gw_host_bridge->live_closures, 1);
  return 1;
}

static void binding_error(struct gw_loader_error *error, int status) {
  int code = status == GW_BINDING_MEMORY     ? GW_E_CAPACITY
             : status == GW_BINDING_ARGUMENT ? GW_E_ARGUMENT
                                             : GW_E_BRIDGE;
  const char *text =
      status == GW_BINDING_MEMORY     ? "Cannot allocate native binding storage"
      : status == GW_BINDING_ARGUMENT ? "Invalid or oversized native descriptor"
                                      : "Cannot prepare native libffi closure";
  gw_loader_fail(error, code, text);
}

struct binding *make_binding(uint64_t module, uintptr_t guest,
                             const struct fb_code_origin *origin,
                             const char *sig, struct gw_loader_error *error) {
  if (!module || !guest || !sig || strnlen(sig, FB_SIG) >= FB_SIG) {
    binding_error(error, GW_BINDING_ARGUMENT);
    return NULL;
  }

  pthread_mutex_lock(&bindings_lock);
  int created, status;
  struct binding *b =
      binding_get(module, guest, origin, sig, &created, &status);
  if (b) {
    binding_expose(module);
  }
  pthread_mutex_unlock(&bindings_lock);

  if (!b) {
    binding_error(error, status);
  }
  return b;
}

static int binding_idle(void *object) {
  struct binding *b = object;
  return !atomic_load(&b->active);
}

int fh_check_bindings(uint64_t module) {
  pthread_mutex_lock(&bindings_lock);
  int rc = binding_check(module, binding_idle);
  pthread_mutex_unlock(&bindings_lock);
  return rc;
}

int release_bindings(uint64_t module) {
  pthread_mutex_lock(&bindings_lock);
  int rc = binding_check(module, binding_idle);
  if (rc == GW_BINDING_OK) {
    rc = binding_release(module);
  }
  pthread_mutex_unlock(&bindings_lock);
  return rc;
}

int fh_rollback_bindings(uint64_t module) {
  pthread_mutex_lock(&bindings_lock);
  int rc = binding_rollback(module);
  pthread_mutex_unlock(&bindings_lock);
  return rc;
}

void fh_bindings_finish(void) {
  pthread_mutex_lock(&bindings_lock);
  binding_finish();
  pthread_mutex_unlock(&bindings_lock);

  pthread_mutex_lock(&registrations_lock);
  if (gw_slot_destroy(registrations)) {
    registrations = NULL;
  }
  pthread_mutex_unlock(&registrations_lock);
}

/* Caller holds registrations_lock. Weak ownership must not pin a loader. */
static uint64_t new_registration(JNIEnv *env, jclass cls, uint64_t module) {
  if (!registrations) {
    registrations = fh_slot_create(sizeof(struct registered_class),
                                   _Alignof(struct registered_class), 0,
                                   GW_REGISTRATION_INITIAL_CAPACITY);
  }

  uint64_t token = 0;
  struct registered_class *record =
      gw_slot_insert(registrations, -1, 0, &token);
  if (record) {
    jweak weak = (*env)->NewWeakGlobalRef(env, cls);
    if (weak) {
      *record = (struct registered_class){
          .module = module, .clazz = weak, .pending = 1};
    } else {
      gw_slot_erase(registrations, token);
      token = 0;
    }
  }
  return token;
}

/* One registering library owns a declaring class until its registrations
   retire. Weak refs track ownership without keeping a class loader alive. */
static uint64_t own_registration(JNIEnv *env, jclass cls, uint64_t module,
                                 enum fb_failure *failure) {
  *failure = FB_FAILURE_MEMORY;
  pthread_mutex_lock(&registrations_lock);
  for (size_t i = 0; i < gw_slot_capacity(registrations); i++) {
    uint64_t token;
    struct registered_class *record = gw_slot_at(registrations, i, &token);
    if (record && (*env)->IsSameObject(env, record->clazz, cls)) {
      if (record->module != module || record->pending ||
          record->unregistering) {
        *failure = FB_FAILURE_STATE;
        token = 0;
      } else {
        record->pending++;
      }
      pthread_mutex_unlock(&registrations_lock);
      return token;
    }
  }

  uint64_t token = new_registration(env, cls, module);
  pthread_mutex_unlock(&registrations_lock);
  return token;
}

/* A failed preparation must not reserve a class forever. A class update is
   exclusive while pending; once the attempt reaches the VM the record stays,
   because RegisterNatives may publish a prefix even when it returns JNI_ERR. */
static void finish_registration(JNIEnv *env, uint64_t token, int published) {
  pthread_mutex_lock(&registrations_lock);
  struct registered_class *record = gw_slot_get(registrations, token);
  if (record) {
    record->published |= published;
    record->pending--;

    if (!record->pending && !record->published) {
      (*env)->DeleteWeakGlobalRef(env, record->clazz);
      gw_slot_erase(registrations, token);
    }
  }
  pthread_mutex_unlock(&registrations_lock);
}

/* UnregisterNatives needs a strong jclass, so the weak ref is revived first;
   a cleared weak skips the unregister call but is still deleted. */
int release_registrations(JNIEnv *env, uint64_t module) {
  int result = JNI_OK;
  pthread_mutex_lock(&registrations_lock);

  for (size_t i = 0; i < gw_slot_capacity(registrations); i++) {
    uint64_t token;
    struct registered_class *record = gw_slot_at(registrations, i, &token);
    if (record && record->module == module) {
      if (record->pending || record->unregistering) {
        result = JNI_ERR;
        break;
      }
      jobject cls = (*env)->NewLocalRef(env, record->clazz);
      if (!cls && (*env)->ExceptionCheck(env)) {
        result = JNI_ERR; /* OOM is different from a collected weak class. */
        break;
      }
      if (cls) {
        int rc = (*env)->UnregisterNatives(env, (jclass)cls);
        (*env)->DeleteLocalRef(env, cls);
        if (rc != JNI_OK || (*env)->ExceptionCheck(env)) {
          result = JNI_ERR;
          break;
        }
      }
      (*env)->DeleteWeakGlobalRef(env, record->clazz);
      gw_slot_erase(registrations, token);
    }
  }

  pthread_mutex_unlock(&registrations_lock);
  if (result != JNI_OK) {
    atomic_fetch_add(&gw_host_bridge->errors, 1);
  }
  return result;
}

/* Successful explicit unregister releases class ownership, not module-wide
   closures. Those may still be cached or executing in another class. Class
   mutation is reserved under the lock, but the VM is called without it. */
jint fh_unregister(struct host_context *c, jclass cls) {
  JNIEnv *env = c->env;
  if (!cls) {
    fh_throw(env, FB_FAILURE_ARGUMENT, "UnregisterNatives requires a class");
    return JNI_ERR;
  }
  uint64_t token = 0, owner = 0;
  int borrowed = 0;
  pthread_mutex_lock(&registrations_lock);
  for (size_t i = 0; i < gw_slot_capacity(registrations); i++) {
    uint64_t candidate;
    struct registered_class *r = gw_slot_at(registrations, i, &candidate);
    if (!r || !(*env)->IsSameObject(env, r->clazz, cls)) {
      continue;
    }
    int owns_unload = c->unloading_module && c->module == c->unloading_module &&
                      r->module == c->unloading_module &&
                      !gw_dlopen_is_quarantined();
    if (r->pending || r->unregistering ||
        (c->module && c->module != r->module) ||
        (c->unloading_module && !owns_unload) ||
        (!owns_unload && !gw_loader_scope_enter(r->module))) {
      pthread_mutex_unlock(&registrations_lock);
      fh_throw(env, FB_FAILURE_STATE,
               "Native class mutation is busy or belongs to another module");
      return JNI_ERR;
    }
    borrowed = !owns_unload;
    owner = r->module;
    token = candidate;
    r->unregistering = 1;
    break;
  }
  if (!token) {
    if (c->unloading_module) {
      pthread_mutex_unlock(&registrations_lock);
      fh_throw(env, FB_FAILURE_STATE,
               "JNI_OnUnload can unregister only its own native class");
      return JNI_ERR;
    }

    token = new_registration(env, cls, 0);
    struct registered_class *reservation = gw_slot_get(registrations, token);
    if (!reservation) {
      pthread_mutex_unlock(&registrations_lock);
      fh_throw(env, FB_FAILURE_MEMORY,
               "Cannot reserve native class unregister");
      return JNI_ERR;
    }
    reservation->pending = 0;
    reservation->unregistering = 1;
  }
  pthread_mutex_unlock(&registrations_lock);

  jint result = (*env)->UnregisterNatives(env, cls);
  int safe = result == JNI_OK && !(*env)->ExceptionCheck(env);
  pthread_mutex_lock(&registrations_lock);
  struct registered_class *record = gw_slot_get(registrations, token);
  if (safe || !owner) {
    (*env)->DeleteWeakGlobalRef(env, record->clazz);
    gw_slot_erase(registrations, token);
  }
  /* On uncertain failure the record, closures and image remain reachable. */
  pthread_mutex_unlock(&registrations_lock);
  if (!safe && owner) {
    if (!borrowed) {
      c->unload_unbind_failed = 1;
    }
    gw_dlopen_quarantine();
    atomic_fetch_add(&gw_host_bridge->errors, 1);
    fh_throw(env, FB_FAILURE_STATE,
             "Native unregister failed; discard process");
    result = JNI_ERR;
  }
  if (borrowed) {
    gw_loader_scope_leave(owner);
  }
  return result;
}

/* The caller holds the registration owner's scope and every independent
   code provider's scope through publication. The VM receives a copy with
   trampoline addresses, and one module owns the class registration. */
static jint register_owned(struct host_context *c, jclass cls,
                           const JNINativeMethod *methods,
                           const struct fb_code_origin *origins, jint n,
                           uint64_t owner) {
  enum fb_failure failure;
  uint64_t registration = own_registration(c->env, cls, owner, &failure);
  if (!registration) {
    fh_throw(c->env, failure,
             failure == FB_FAILURE_MEMORY
                 ? "Cannot reserve native class registration"
                 : "Native class belongs to another Guest module");
    return JNI_ERR;
  }

  JNINativeMethod copy[64];
  struct binding *fresh[64];
  int fresh_count = 0;
  pthread_mutex_lock(&bindings_lock);
  for (int i = 0; i < n; i++) {
    int created = 0, status = GW_BINDING_ARGUMENT;
    const char *sig = methods[i].signature;
    struct binding *b = NULL;
    if (sig && methods[i].name && methods[i].name[0] && methods[i].fnPtr &&
        strnlen(sig, FB_SIG) < FB_SIG) {
      b = binding_get(owner, (uintptr_t)methods[i].fnPtr, &origins[i], sig,
                      &created, &status);
    }
    if (!b) {
      while (fresh_count) {
        binding_discard(fresh[--fresh_count]);
      }
      pthread_mutex_unlock(&bindings_lock);
      finish_registration(c->env, registration, 0);
      if (!(*c->env)->ExceptionCheck(c->env)) {
        const char *name = status == GW_BINDING_MEMORY
                               ? "java/lang/OutOfMemoryError"
                           : status == GW_BINDING_ARGUMENT
                               ? "java/lang/IllegalArgumentException"
                               : "java/lang/UnsatisfiedLinkError";
        jclass ex = (*c->env)->FindClass(c->env, name);
        if (ex) {
          (*c->env)->ThrowNew(c->env, ex, "Cannot prepare native bindings");
          (*c->env)->DeleteLocalRef(c->env, ex);
        }
      }
      return JNI_ERR;
    }
    if (created) {
      fresh[fresh_count++] = b;
    }
    copy[i] = methods[i];
    copy[i].fnPtr = b->code;
  }
  binding_expose(owner);
  pthread_mutex_unlock(&bindings_lock);

  /* A VM may install a prefix before reporting failure. Once passed to the
     VM these closures stay owned by the module, even on JNI_ERR. */
  jint result = (*c->env)->RegisterNatives(c->env, cls, copy, n);
  finish_registration(c->env, registration, 1);
  if (result != JNI_OK) {
    fh_throw(c->env, FB_FAILURE_STATE, "VM rejected native registration");
  }
  return result;
}

static uint64_t registration_origins(struct host_context *c,
                                     const JNINativeMethod *methods, int n,
                                     struct fb_code_origin *origins) {
  uint64_t owner = c->module;
  for (int i = 0; i < n; i++) {
    struct fb_code_origin *origin = &origins[i];
    jvalue args[FB_ARGS + 2] = {{.l = (jobject)origin}};
    fh_command(c, FB_CODE_ORIGIN, (uintptr_t)methods[i].fnPtr, NULL, args);
    if (c->command_error || origin->retention == FB_CODE_UNKNOWN ||
        (origin->retention == FB_CODE_INDEPENDENT && !origin->module)) {
      return 0;
    }

    if (!c->module) {
      if (owner && owner != origin->module) {
        return 0;
      }
      owner = origin->module;
    }
    if (origin->module == owner) {
      origin->retention = FB_CODE_DEPENDENCY;
    }
  }
  return owner;
}

jint fh_register(struct host_context *c, jclass cls,
                 const JNINativeMethod *methods, jint n) {
  if (n < 0 || n > 64 || !cls || (n && !methods)) {
    fh_throw(c->env, FB_FAILURE_ARGUMENT,
             "RegisterNatives requires a class and 0..64 methods");
    return JNI_ERR;
  }
  if (!n) {
    return JNI_OK;
  }

  struct fb_code_origin origins[64] = {0};
  uint64_t owner = registration_origins(c, methods, n, origins);
  if (!owner || !gw_loader_scope_enter(owner)) {
    fh_throw(c->env, FB_FAILURE_STATE,
             "Native registration needs a live owner and retained code");
    return JNI_ERR; /* CLOSING/quarantined modules cannot publish VM entries. */
  }

  int held = 0;
  for (; held < n; held++) {
    if (origins[held].retention == FB_CODE_INDEPENDENT &&
        !gw_loader_scope_enter(origins[held].module)) {
      break;
    }
  }
  jint result = JNI_ERR;
  if (held == n) {
    result = register_owned(c, cls, methods, origins, n, owner);
  } else {
    fh_throw(c->env, FB_FAILURE_STATE, "Native code provider is retiring");
  }
  while (held) {
    if (origins[--held].retention == FB_CODE_INDEPENDENT) {
      gw_loader_scope_leave(origins[held].module);
    }
  }
  gw_loader_scope_leave(owner);
  return result;
}
