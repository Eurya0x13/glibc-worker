#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_internal.h"
#include "jni_vm_adapter.h"
#include "jni_signature.h"
#include "typed_native.h"
#include "binding_table.h"
#include "forward_entry.h"
#include "registration_store.h"
#include "slot_store.h"
#include "resource_limits.h"
#include "dlopen_backend.h"
#if GW_ENTRY_LOCAL_REFERENCES
#include "domain_runtime.h"
#include "direct_handoff.h"
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal.h"
#include "domain_unwind.h"
extern int gw_domain_host_active(void);
#endif

static pthread_mutex_t bindings_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t registrations_lock = PTHREAD_MUTEX_INITIALIZER;

static struct gw_slot_store *registrations;

static void zero_native_result(const struct binding *binding, void *result) {
  if (result && binding->result != 'V') {
    size_t size = binding->result == 'F'   ? sizeof(jfloat)
                  : binding->result == 'D' ? sizeof(jdouble)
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

  for (int i = 0; i < b->ffi->plan.count; i++) {
    jvalue *arg = &args[i + 1];
    const void *value = values[i + 2];
    switch (b->ffi->plan.types[i]) {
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
  if (gw_vm_handles) return;
  if (entry_ref && fh_add_entry_refs(c, entry_ref, args, slots, count)) {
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
  jobject ref = b->result == 'L' ? fh_ref(c, out->l) : NULL;
#if GW_ENTRY_LOCAL_REFERENCES
  if (c->entry_vm_frame_pushed) {
    ref = (*env)->PopLocalFrame(env, ref);
  }
#else
  ref = (*env)->PopLocalFrame(env, ref);
#endif
  fh_drop_locals(c, depth);

  if (b->result == 'L') {
    out->l = ref;
  }
  if (b->result != 'V') {
    /* libffi returns sub-word integers in a word-sized slot. */
    memcpy(result, out,
           b->result == 'F'   ? sizeof(jfloat)
           : b->result == 'D' ? sizeof(jdouble)
                              : sizeof(ffi_arg));
  }
}

#if !defined(GW_DOMAIN_NONLOCAL) && !GW_RPC_PROFILE
static int push_native_frame(JNIEnv *env, struct gw_forward_frame *frame) {
  struct host_context *c = fh_context(env, NULL);
  if (!c) {
    return 0;
  }
  int lazy = 0;
#if GW_ENTRY_LOCAL_REFERENCES
  lazy = gw_domain_borrowed();
#endif
  if (!lazy && (*env)->PushLocalFrame(env, 512) != JNI_OK) {
    return 0;
  }

  *frame = (struct gw_forward_frame){c,
                                     &c->module,
                                     &c->local_depth,
                                     &c->marshal_error,
                                     &c->entry_local_depth,
                                     &c->entry_vm_frame_pushed,
                                     lazy};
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
   loaded, its code provider. The selected runtime owns the reference representation. */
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

#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
enum { GW_ARM64_FAST_SLOTS = 2048, GW_ARM64_FAST_STUB_STRIDE = 16 };

extern const char gw_arm64_fast_stubs[];
extern const char gw_arm64_guest_slot_dispatch[];
extern const char gw_arm64_guest_tls_dispatch[];
__attribute__((visibility(
    "hidden"))) struct binding *gw_arm64_fast_bindings[GW_ARM64_FAST_SLOTS];
static _Atomic uint64_t fast_slot_bits[GW_ARM64_FAST_SLOTS / 64];

_Static_assert(offsetof(struct binding, scope) +
                       sizeof(struct gw_dlopen_scope_plan) <=
                   64,
               "ARM64 binding target and scope must fit one cache line");
_Static_assert(sizeof(struct gw_jni_guest_stubs_v1) == 32 &&
                   GW_ARM64_FAST_SLOTS == 2048 &&
                   GW_ARM64_FAST_STUB_STRIDE == 16 &&
                   sizeof(gw_arm64_fast_bindings[0]) == 8,
               "Guest wrapper ABI v1");
static const struct gw_jni_guest_stubs_v1 guest_stubs = {
    1, sizeof guest_stubs, gw_arm64_fast_stubs, gw_arm64_fast_bindings,
    gw_arm64_guest_slot_dispatch};
static const struct gw_jni_guest_stubs_v1 guest_tls_stubs = {
    2, sizeof guest_tls_stubs, gw_arm64_fast_stubs, gw_arm64_fast_bindings,
    gw_arm64_guest_tls_dispatch};

static int alloc_fast_slot(struct binding *b, unsigned tag) {
  for (int w = 0; w < GW_ARM64_FAST_SLOTS / 64; w++) {
    uint64_t cur =
        atomic_load_explicit(&fast_slot_bits[w], memory_order_relaxed);
    while (cur != ~UINT64_C(0)) {
      int bit = __builtin_ctzll(~cur);
      uint64_t next = cur | (UINT64_C(1) << bit);
      if (atomic_compare_exchange_weak_explicit(&fast_slot_bits[w], &cur, next,
                                                memory_order_acq_rel,
                                                memory_order_relaxed)) {
        int slot = w * 64 + bit;
        gw_arm64_fast_bindings[slot] =
            (struct binding *)((uintptr_t)b | (uintptr_t)tag);
        return slot;
      }
    }
  }
  return -1;
}

static void free_fast_slot(int slot) {
  gw_arm64_fast_bindings[slot] = NULL;
  atomic_fetch_and_explicit(&fast_slot_bits[slot / 64],
                            ~(UINT64_C(1) << (slot % 64)),
                            memory_order_release);
}

struct gw_fast_callin_state {
  JNIEnv *guest_env;
  uintptr_t guest_sp;
  struct jni_domain_context *domain_ctx;
  struct host_context *host_ctx;
  struct gw_carrier_fast_tls *tls;
  struct gw_binding_guard guard;
  uint64_t provider;
  uint64_t saved_module;
  uint64_t saved_guest_module;
  uintptr_t saved_host_sp;
  uintptr_t saved_guest_sp;
  uintptr_t platform_tp;
  int saved_local_depth;
  int saved_entry_depth;
  int saved_entry_pushed;
  int saved_marshal_error;
  union {
    struct entry_local_frame entry_ref;
    _Atomic uint64_t *lease;
  };
};

_Static_assert(offsetof(struct gw_fast_callin_state, guest_env) == 0 &&
                   offsetof(struct gw_fast_callin_state, guest_sp) == 8 &&
                   offsetof(struct gw_fast_callin_state, domain_ctx) == 16 &&
                   sizeof(struct gw_fast_callin_state) <= 608 &&
                   sizeof(jvalue) == sizeof(uint64_t) &&
                   _Alignof(struct binding) >= 4,
               "ARM64 fast call-in frame ABI");

static __attribute__((noinline, cold)) void fast_callin_throw_quarantined(
    JNIEnv *env) {
  if (!(*env)->ExceptionCheck(env)) {
    jclass error = (*env)->FindClass(env, "java/lang/UnsatisfiedLinkError");
    if (error) {
      (*env)->ThrowNew(env, error, "Guest bridge quarantined; discard process");
      (*env)->DeleteLocalRef(env, error);
    }
  }
}

static __attribute__((noinline, cold)) void fast_callin_refs_slow(
    struct host_context *c, struct binding *b, uint64_t *xregs,
    struct entry_local_frame *ef) {
  int slots[8];
  int count = 0;
  unsigned mask = b->fast_ref_mask;
  while (mask) {
    int bit = __builtin_ctz(mask);
    mask &= mask - 1;
    int reg = bit + 1;
    if (xregs[reg]) {
      slots[count++] = reg;
    }
  }
  if (!fh_add_entry_refs(c, ef, (jvalue *)xregs, slots, count)) {
    if (count == 1) {
      jvalue *arg = &((jvalue *)xregs)[slots[0]];
      arg->l = fh_add_ref(c, arg->l, H_LOCAL);
    } else if (count > 1) {
      fh_add_local_args(c, (jvalue *)xregs, slots, count);
    }
  }
}

static __attribute__((noinline, cold)) void fast_callin_unwind_scopes(
    struct binding *b, struct gw_fast_callin_state *state,
    struct gw_carrier_fast_tls *tls, uint64_t provider) {
  if (provider) {
    gw_dlopen_scope_leave_cached(provider, tls->module_thread);
  }
  gw_dlopen_scope_leave_cached(b->module, tls->module_thread);
  gw_host_binding_guard_leave(&state->guard, &b->active);
}

static __attribute__((noinline, cold)) void fast_callin_domain_fail(
    JNIEnv *env, struct binding *b, struct gw_fast_callin_state *state,
    struct gw_carrier_fast_tls *tls, uint64_t provider, int domain_err) {
  fast_callin_unwind_scopes(b, state, tls, provider);
  fh_throw(env, FB_FAILURE_STATE,
           domain_err == GW_E_QUARANTINED
               ? "Host signal router quarantined; discard process"
           : domain_err == GW_E_BUSY ? "Guest loader transaction is active"
                                     : "Guest carrier is not ready");
}

static __attribute__((noinline, cold)) void fast_callin_frame_fail(
    JNIEnv *env, struct binding *b, struct gw_fast_callin_state *state,
    struct gw_carrier_fast_tls *tls, uint64_t provider, uintptr_t platform_tp,
    enum fb_failure failure) {
  gw_domain_fast_leave_tls(tls, platform_tp);
  fast_callin_unwind_scopes(b, state, tls, provider);
  fh_throw(env, failure, failure == FB_FAILURE_DEPTH
                             ? "Guest stack exhausted by JNI arguments"
                             : "Cannot grow Host bridge frames");
  atomic_fetch_add(&gw_host_bridge->errors, 1);
}

static __attribute__((noinline, cold)) void fast_callin_marshal_fail(
    struct host_context *c, struct jni_domain_context *ctx, struct binding *b,
    struct gw_fast_callin_state *state, struct gw_carrier_fast_tls *tls,
    uint64_t provider, uintptr_t platform_tp, int next_depth) {
  fh_drop_locals(c, next_depth);
  *ctx->guest_module = state->saved_guest_module;
  (*ctx->guest_depth)--;
  c->depth--;
  c->marshal_error = state->saved_marshal_error;
  c->entry_vm_frame_pushed = state->saved_entry_pushed;
  c->entry_local_depth = state->saved_entry_depth;
  c->local_depth = state->saved_local_depth;
  c->module = state->saved_module;
  gw_domain_fast_leave_tls(tls, platform_tp);
  fast_callin_unwind_scopes(b, state, tls, provider);
}

/* The wrapper owns the local frame only for a VM entry. Native handles
   independently select the prepared module lease and leave xregs intact,
   including SDK dispatch for array, FP and synchronized signatures. */
enum callin_kind { SDK_FRAME, SDK_STACK_FRAME, VM_FRAME };
static inline __attribute__((always_inline)) void *fast_callin_enter(
    struct binding *b, JNIEnv *env, uint64_t *xregs,
    struct gw_fast_callin_state *state, void **cache, enum callin_kind kind,
    int native_handles, const void *stack_args) {
  /* The TLS object outlives context retirement. Only cache its address.
     The Host, domain and module guards below are checked on every call. */
  struct gw_carrier_fast_tls *tls = cache ? *cache : NULL;
  if (__builtin_expect(!tls, 0)) {
    tls = &gw_carrier_tls;
    if (cache) *cache = tls;
  }
  int quarantined =
      __builtin_expect(tls->quarantined != NULL, 1)
          ? atomic_load_explicit(tls->quarantined, memory_order_relaxed) != 0
          : gw_dlopen_is_quarantined();
  if (__builtin_expect(quarantined, 0)) {
    fast_callin_throw_quarantined(env);
    return NULL;
  }

  uint64_t provider =
      b->origin.retention == FB_CODE_INDEPENDENT ? b->origin.module : 0;
  gw_binding_enter_fast(b, &b->active, &state->guard, &tls->binding_thread);
  if (native_handles) {
    state->lease = gw_dlopen_try_scope(&b->scope, tls->module_thread,
                                        tls->quarantined);
  }
  if ((!native_handles || !state->lease) &&
      __builtin_expect(!gw_dlopen_scope_enter_cached(b->module,
                                                     &tls->module_thread), 0)) {
    gw_host_binding_guard_leave(&state->guard, &b->active);
    fh_throw(env, FB_FAILURE_STATE, "Guest binding or its provider is retired");
    return NULL;
  }
  if (__builtin_expect(provider && !gw_dlopen_scope_enter_cached(
                                       provider, &tls->module_thread),
                       0)) {
    fast_callin_unwind_scopes(b, state, tls, 0);
    fh_throw(env, FB_FAILURE_STATE, "Guest binding or its provider is retired");
    return NULL;
  }

  struct host_context *c = tls->host;
  if (__builtin_expect(!c || c->env != env, 0)) {
    c = fh_context(env, NULL);
    if (!c) {
      fast_callin_unwind_scopes(b, state, tls, provider);
      return NULL;
    }
  }

  uintptr_t platform_tp = 0;
  int domain_err = gw_domain_fast_enter_tls(tls, &platform_tp);
  if (__builtin_expect(domain_err, 0)) {
    fast_callin_domain_fail(env, b, state, tls, provider, domain_err);
    return NULL;
  }

  struct jni_domain_context *ctx = tls->domain;
  if (__builtin_expect(c->depth + 1 >= FB_DEPTH, 0) &&
      !fb_ensure_frame(ctx->direct_context, c->depth + 1)) {
    fast_callin_frame_fail(env, b, state, tls, provider, platform_tp,
                           FB_FAILURE_MEMORY);
    return NULL;
  }

  state->guest_env = ctx->guest_env;
  state->guest_sp = (ctx->exchange.guest.sp - 16) & ~(uintptr_t)15;
  if (kind == SDK_STACK_FRAME) {
    /* The Host argument area stays live and GC-visible for the whole
       invocation. Copy only the outgoing ABI slots, including JNI handles,
       below the suspended Guest frame. A nested call gets its own area. */
    uintptr_t sp = gw_arm64_argument_sp(
        ctx->exchange.stack_low, ctx->exchange.stack_high,
        ctx->exchange.guest.sp, b->stack_words);
    if (!native_handles || !stack_args || !sp) {
      fast_callin_frame_fail(env, b, state, tls, provider, platform_tp,
                             FB_FAILURE_DEPTH);
      return NULL;
    }
    memcpy((void *)sp, stack_args, b->stack_words * sizeof(uint64_t));
    state->guest_sp = sp;
  }
  state->domain_ctx = ctx;
  state->host_ctx = c;
  state->tls = tls;
  state->provider = provider;
  state->saved_host_sp = ctx->exchange.host.sp;
  state->saved_guest_sp = ctx->exchange.guest.sp;
  state->platform_tp = platform_tp;
  state->saved_module = c->module;
  state->saved_local_depth = c->local_depth;
  state->saved_entry_depth = c->entry_local_depth;
  state->saved_entry_pushed = c->entry_vm_frame_pushed;
  state->saved_marshal_error = c->marshal_error;
  state->saved_guest_module = *ctx->guest_module;

  c->module = b->module;
  int next_depth = c->local_depth + 1;
  c->local_depth = next_depth;
  /* Disable the extra lazy PushLocalFrame for a VM-owned invocation.
     Explicit Guest Push/Pop and logical reference retirement still use
     local_depth. A nested non-VM entry installs its own lazy frame. */
  c->entry_local_depth = kind == VM_FRAME ? 0 : next_depth;
  c->entry_vm_frame_pushed = 0;
  c->marshal_error = 0;
  c->depth++;
  (*ctx->guest_depth)++;
  *ctx->guest_module = b->module;

  /* The VM already supplied JNI handles rooted in its native wrapper.
   * Do not allocate epochs or rewrite the incoming register image. */
  if (native_handles) return (void *)b->guest;
#ifndef GW_TEST_LOCAL_REF_COUNTS
  if (__builtin_expect(
          tls->epoch_end - tls->epoch_next >= 8 ||
              gw_entry_refs_lease(&tls->epoch_next, &tls->epoch_end),
          1)) {
    uint64_t first = tls->epoch_next;
    struct entry_local_frame *ef = &state->entry_ref;
    ef->previous = c->entry_ref;
    ef->first_epoch = first;
    ef->level = next_depth;
    ef->has_table_refs = 0;
    ef->callback_live = 0;
    ef->overflow = NULL;
    // x1 is always the receiver or class. Most scalar methods have no
    // other references, so consume it without a bit scan or indexed loads.
    unsigned count = 0;
    if (__builtin_expect(xregs[1] != 0, 1)) {
      ef->references[0] = (jobject)(uintptr_t)xregs[1];
      xregs[1] = (uintptr_t)gw_entry_ref_encode(first);
      count = 1;
    }
    unsigned mask = b->fast_ref_mask & ~1U;
    while (mask) {
      int bit = __builtin_ctz(mask);
      mask &= mask - 1;
      int reg = bit + 1;
      uint64_t val = xregs[reg];
      if (val) {
        ef->references[count] = (jobject)(uintptr_t)val;
        xregs[reg] =
            (uint64_t)(uintptr_t)gw_entry_ref_encode(first + (uint64_t)count);
        count++;
      }
    }
    ef->argc = count;
    ef->live = count;
    tls->epoch_next = first + (uint64_t)count;
    c->entry_ref = ef;
  } else
#endif
  {
    fast_callin_refs_slow(c, b, xregs, &state->entry_ref);
    if (__builtin_expect(c->marshal_error, 0)) {
      fast_callin_marshal_fail(c, ctx, b, state, tls, provider, platform_tp,
                               next_depth);
      return NULL;
    }
  }

  return (void *)b->guest;
}

static __attribute__((noinline, cold)) uint64_t fast_callin_leave_ref_slow(
    struct host_context *c, struct binding *b,
    struct gw_fast_callin_state *state, uint64_t raw_ret) {
  JNIEnv *env = c->env;
  jobject ref = NULL;
  if (b->result == 'L' && raw_ret) {
    jobject tok = (jobject)(uintptr_t)raw_ret;
    if (gw_entry_ref_tagged(tok)) {
      ref = gw_entry_ref_fast_resolve(c->entry_ref, tok);
    }
    if (!ref) {
      ref = fh_ref(c, tok);
    }
  }
  if (c->entry_vm_frame_pushed) {
    ref = (*env)->PopLocalFrame(env, ref);
  }
#ifndef GW_TEST_LOCAL_REF_COUNTS
  if (c->entry_ref == &state->entry_ref && !state->entry_ref.has_table_refs &&
      !state->entry_ref.overflow) {
    c->entry_ref = state->entry_ref.previous;
  } else {
    fh_drop_locals(c, state->saved_local_depth + 1);
  }
#else
  fh_drop_locals(c, state->saved_local_depth + 1);
#endif
  return b->result == 'L' ? (uint64_t)(uintptr_t)ref : raw_ret;
}

static inline __attribute__((always_inline)) uint64_t fast_callin_leave(
    struct binding *b, struct gw_fast_callin_state *state, uint64_t raw_ret,
    enum callin_kind kind, int native_handles) {
  struct host_context *c = state->host_ctx;
  struct jni_domain_context *ctx = state->domain_ctx;
  struct gw_carrier_fast_tls *tls = state->tls;

  ctx->exchange.host.sp = state->saved_host_sp;
  ctx->exchange.guest.sp = state->saved_guest_sp;
  *ctx->guest_module = state->saved_guest_module;
  (*ctx->guest_depth)--;
  c->depth--;

  uint64_t out = raw_ret;
  if (native_handles) {
    /* Only a non-VM wrapper can have pushed an extra lazy JNI frame. */
    if (kind == SDK_FRAME && c->entry_vm_frame_pushed) {
      jobject ref = b->result == 'L' ? (jobject)(uintptr_t)raw_ret : NULL;
      ref = (*c->env)->PopLocalFrame(c->env, ref);
      if (b->result == 'L') out = (uint64_t)(uintptr_t)ref;
    }
  } else
#ifndef GW_TEST_LOCAL_REF_COUNTS
  if (__builtin_expect(b->result != 'L' && !c->entry_vm_frame_pushed &&
                           c->entry_ref == &state->entry_ref &&
                           !state->entry_ref.has_table_refs &&
                           !state->entry_ref.overflow,
                       1)) {
    c->entry_ref = state->entry_ref.previous;
  } else {
    out = fast_callin_leave_ref_slow(c, b, state, raw_ret);
  }
#else
  out = fast_callin_leave_ref_slow(c, b, state, raw_ret);
#endif

  c->marshal_error = state->saved_marshal_error;
  c->entry_vm_frame_pushed = state->saved_entry_pushed;
  c->entry_local_depth = state->saved_entry_depth;
  c->local_depth = state->saved_local_depth;
  c->module = state->saved_module;

  gw_domain_fast_leave_tls(tls, state->platform_tp);
  if (__builtin_expect(state->provider != 0, 0)) {
    gw_dlopen_scope_leave_cached(state->provider, tls->module_thread);
  }
  if (native_handles && state->lease) {
    gw_dlopen_end_scope(&b->scope, state->lease);
  } else {
    gw_dlopen_scope_leave_cached(b->module, tls->module_thread);
  }
  gw_binding_leave_fast(&state->guard, &b->active);
  return out;
}

__attribute__((visibility("hidden"))) void *gw_fast_callin_enter(
    struct binding *b, JNIEnv *env, uint64_t *xregs,
    struct gw_fast_callin_state *state, void **cache) {
  return fast_callin_enter(b, env, xregs, state, cache, SDK_FRAME, gw_vm_handles,
                           NULL);
}

__attribute__((visibility("hidden"))) uint64_t gw_fast_callin_leave(
    struct binding *b, struct gw_fast_callin_state *state, uint64_t raw_ret) {
  return fast_callin_leave(b, state, raw_ret, SDK_FRAME, gw_vm_handles);
}

/* Only the full SDK entry can supply a suspended Host argument area. */
__attribute__((visibility("hidden"))) void *gw_fast_stack_enter(
    struct binding *b, JNIEnv *env, uint64_t *xregs,
    struct gw_fast_callin_state *state, void **cache, const void *stack_args) {
  return fast_callin_enter(b, env, xregs, state, cache, SDK_STACK_FRAME, 1,
                           stack_args);
}

/* This frame lives on the Host stack across Guest callbacks. The JavaThread
 * cache may be populated on the first entry, so never roll back its TLS word. */
struct inline_callin_frame {
  struct gw_fast_callin_state state;
  struct gw_jni_guest_carrier_v3 *carrier;
  uintptr_t previous_sp;
  void *previous_domain;
};

_Static_assert(offsetof(struct inline_callin_frame, state) == 0 &&
                   sizeof(struct inline_callin_frame) <= 608 &&
                   _Alignof(struct inline_callin_frame) <= 16 &&
                   sizeof(struct gw_jni_guest_carrier_v3) == 24 &&
                   offsetof(struct gw_jni_guest_carrier_v3, tls) == 0 &&
                   offsetof(struct gw_jni_guest_carrier_v3, guest_sp) == 8 &&
                   offsetof(struct gw_jni_guest_carrier_v3, domain) == 16 &&
                   sizeof(struct gw_jni_guest_stubs_v3) == 48 &&
                   offsetof(struct gw_jni_guest_stubs_v3, enter) == 32 &&
                   offsetof(struct gw_jni_guest_stubs_v3, leave) == 40,
               "ARM64 inline JNI wrapper ABI");

static void *inline_callin_enter(void *binding, JNIEnv *env, uint64_t *xregs,
                                 void *storage,
                                 struct gw_jni_guest_carrier_v3 *carrier) {
  struct inline_callin_frame *frame = storage;
  void *target = fast_callin_enter(binding, env, xregs, &frame->state,
                                   &carrier->tls, VM_FRAME, gw_vm_handles, NULL);
  if (target) {
    frame->carrier = carrier;
    frame->previous_sp = carrier->guest_sp;
    frame->previous_domain = carrier->domain;
    carrier->guest_sp = frame->state.guest_sp;
    carrier->domain = frame->state.domain_ctx;
  }
  return target;
}

static uint64_t inline_callin_leave(void *binding, void *storage, uint64_t result) {
  struct inline_callin_frame *frame = storage;
  frame->carrier->guest_sp = frame->previous_sp;
  frame->carrier->domain = frame->previous_domain;
  return fast_callin_leave(binding, &frame->state, result, VM_FRAME, gw_vm_handles);
}

static const struct gw_jni_guest_stubs_v3 guest_inline_stubs = {
    {GW_JNI_GUEST_STUBS_V3, sizeof guest_inline_stubs, gw_arm64_fast_stubs, gw_arm64_fast_bindings,
     gw_arm64_guest_tls_dispatch},
    inline_callin_enter,
    inline_callin_leave};

_Static_assert(sizeof(struct gw_fast_callin_state) <= 576,
               "VM reserves the last 32 bytes of a V5 call frame");

static __attribute__((noinline)) void *vm_compat_enter(
    void *binding, JNIEnv *env, uint64_t *xregs, void *storage, void **cache) {
  return fast_callin_enter(binding, env, xregs, storage, cache, VM_FRAME, 0,
                           NULL);
}

static __attribute__((noinline)) uint64_t vm_compat_leave(
    void *binding, void *storage, uint64_t result) {
  return fast_callin_leave(binding, storage, result, VM_FRAME, 0);
}

static void *vm_callin_enter(void *binding, JNIEnv *env, uint64_t *xregs,
                             void *storage,
                             struct gw_jni_guest_carrier_v3 *carrier) {
  if (!gw_vm_handles)
    return vm_compat_enter(binding, env, xregs, storage, &carrier->tls);
  return fast_callin_enter(binding, env, xregs, storage, &carrier->tls, VM_FRAME,
                           1, NULL);
}

static uint64_t vm_callin_leave(void *binding, void *storage, uint64_t result) {
  if (!gw_vm_handles) return vm_compat_leave(binding, storage, result);
  return fast_callin_leave(binding, storage, result, VM_FRAME, 1);
}

static const struct gw_jni_guest_stubs_v3 guest_vm_stubs = {
    {GW_JNI_GUEST_STUBS_V5, sizeof guest_vm_stubs, gw_arm64_fast_stubs,
     gw_arm64_fast_bindings, gw_arm64_guest_tls_dispatch},
    vm_callin_enter, vm_callin_leave};
#endif

const struct gw_jni_guest_stubs_v1 *gw_jni_get_guest_stubs_v1(void) {
#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  return &guest_stubs;
#else
  return NULL;
#endif
}

const struct gw_jni_guest_stubs_v1 *gw_jni_get_guest_stubs_v2(void) {
#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  return &guest_tls_stubs;
#else
  return NULL;
#endif
}

const struct gw_jni_guest_stubs_v3 *gw_jni_get_guest_stubs_v3(void) {
#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  return &guest_inline_stubs;
#else
  return NULL;
#endif
}

const struct gw_jni_guest_stubs_v3 *gw_jni_get_guest_stubs_v5(void) {
#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  return &guest_vm_stubs;
#else
  return NULL;
#endif
}

/* Called by the Zig Host store. The registry supplies stable,
   zero-initialized storage and publishes it only after preparation succeeds. */
int fh_binding_prepare(struct binding *b, uint64_t module, uintptr_t guest,
                       const char *sig) {
  struct gw_jni_plan plan = {0};
  int status = gw_jni_parse(sig, &plan);
  if (status != GW_JNI_VALID) {
    return status == GW_JNI_CAPACITY ? GW_BINDING_LIMIT : GW_BINDING_ARGUMENT;
  }

  b->result = plan.result;
  b->sig = sig;
  b->guest = guest;
  b->module = module;
#if GW_ENTRY_LOCAL_REFERENCES
  b->entry_local = gw_domain_borrowed();
#endif
  atomic_init(&b->active, 0);

#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  if (b->entry_local) {
    int int_regs = 0;
    int fp_regs = 0;
    uint8_t ref_mask = 1U; /* bit 0 = x1 (receiver) */
    for (int j = 0; j < plan.count; j++) {
      char kind = plan.types[j];
      if (kind == 'F' || kind == 'D') {
        fp_regs++;
      } else {
        if (kind == 'L' && int_regs < 6) {
          ref_mask |= (uint8_t)(1U << (int_regs + 1));
        }
        int_regs++;
      }
    }
    /* AAPCS64, stage C. JNI has only scalar or pointer parameters. JNI
       reserves x0 and x1. Each remaining argument beyond its own register
       bank occupies one eight-byte stack slot in original argument order.
       The token path still needs libffi to translate stacked references. */
    _Static_assert(GW_JNI_MAX_ARGS <= UINT8_MAX, "stack slot count");
    int words = (int_regs > 6 ? int_regs - 6 : 0) +
                (fp_regs > 8 ? fp_regs - 8 : 0);
    if (!words || gw_vm_handles) {
      if (gw_vm_handles) gw_dlopen_prepare_scope(module, &b->scope);
      /* The full-entry tag also keeps interpreter inlining from discarding
         the original SP before the SDK can read stack arguments. */
      int full = words || fp_regs || plan.result == 'F' || plan.result == 'D';
      /* Bit 0 hands the binding to the full SDK entry. Bit 1 selects
         stacked arguments there. HotSpot only inlines untagged entries. */
      unsigned tag = words ? 3U : full ? 1U : 0U;
      int slot = alloc_fast_slot(b, tag);
      if (slot >= 0) {
        b->stack_words = (uint8_t)words;
        b->fast_ref_mask = ref_mask;
        b->fast_callin = full ? 1 : 2;
        b->fast_slot = (uint16_t)slot;
        b->code = (void *)(gw_arm64_fast_stubs +
                           (size_t)slot * GW_ARM64_FAST_STUB_STRIDE);
        atomic_fetch_add(&gw_host_bridge->live_closures, 1);
        return GW_BINDING_OK;
      }
    }
  }
#endif

  /* JNI parsing limits count to GW_JNI_MAX_ARGS. Only the fallback keeps
     a CIF and exactly the pointer slots for this signature, including
     JNIEnv and the receiver. The registry publishes after setup succeeds. */
  size_t count = (size_t)plan.count + 2;
  struct binding_ffi *ffi = malloc(sizeof(*ffi) + count * sizeof(*ffi->args));
  if (!ffi) {
    return GW_BINDING_MEMORY;
  }
  ffi->plan = plan;
  ffi->args[0] = ffi->args[1] = &ffi_type_pointer;
  for (int j = 0; j < plan.count; ++j) {
    ffi->args[j + 2] = jni_ffi_type(plan.types[j]);
  }
  if (ffi_prep_cif(&ffi->cif, FFI_DEFAULT_ABI, (unsigned)count,
                   jni_ffi_type(plan.result), ffi->args) != FFI_OK) {
    free(ffi);
    return GW_BINDING_FFI;
  }

  void *code;
  ffi->closure = ffi_closure_alloc(sizeof(ffi_closure), &code);
  if (!ffi->closure) {
    free(ffi);
    return GW_BINDING_MEMORY;
  }

  if (ffi_prep_closure_loc(ffi->closure, &ffi->cif, ffi_native, b, code) !=
      FFI_OK) {
    ffi_closure_free(ffi->closure);
    free(ffi);
    return GW_BINDING_FFI;
  }
#ifndef GW_DOMAIN_NONLOCAL
  b->native_shape = gw_native_shape(plan.count, plan.types, plan.result);
#endif
  b->ffi = ffi;
  b->code = code;
  atomic_fetch_add(&gw_host_bridge->live_closures, 1);
  return GW_BINDING_OK;
}

/* Quiescence is a caller precondition; active detects a violated contract,
   but cannot protect a VM thread about to enter a stale executable address. */
int fh_binding_retire(struct binding *b) {
  if (atomic_load(&b->active) || gw_host_binding_in_use(b)) {
    atomic_fetch_add(&gw_host_bridge->errors, 1);
    return 0;
  }

#if defined(__ANDROID__) && defined(__aarch64__) && GW_DIRECT_HANDOFF && \
    GW_ENTRY_LOCAL_REFERENCES
  if (b->fast_callin) {
    free_fast_slot(b->fast_slot);
    b->fast_callin = 0;
    atomic_fetch_sub(&gw_host_bridge->live_closures, 1);
    return 1;
  }
#endif
  ffi_closure_free(b->ffi->closure);
  free(b->ffi);
  b->ffi = NULL;
  atomic_fetch_sub(&gw_host_bridge->live_closures, 1);
  return 1;
}

static void binding_error(struct gw_loader_error *error, int status) {
  int code = (status == GW_BINDING_MEMORY || status == GW_BINDING_LIMIT)
                 ? GW_E_CAPACITY
             : status == GW_BINDING_ARGUMENT ? GW_E_ARGUMENT
                                             : GW_E_BRIDGE;
  const char *text =
      status == GW_BINDING_MEMORY     ? "Cannot allocate native binding storage"
      : status == GW_BINDING_LIMIT    ? "Guest JNI descriptor exceeds VM limits"
      : status == GW_BINDING_ARGUMENT ? "Invalid or oversized native descriptor"
                                      : "Cannot prepare native libffi closure";
  gw_loader_fail(error, code, text);
}

struct binding *make_binding(uint64_t module, uintptr_t guest,
                             const struct fb_code_origin *origin,
                             const char *sig, struct gw_loader_error *error) {
  if (!module || !guest || !sig) {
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
  return !atomic_load(&b->active) && !gw_host_binding_in_use(b);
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

static int same_class(JNIEnv *env, jweak weak, jclass cls) {
  return (*env)->IsSameObject(env, weak, cls);
}

struct registration_request {
  uint64_t token;
  jweak spare;
  int created;
};

/* Returns with registrations_lock held so the caller can claim the record.
   Weak allocation may run VM code, so retry identity after taking the lock
   again. A spare reference belongs to the caller after it unlocks. */
static struct registration_request lock_registration(JNIEnv *env, jclass cls,
                                                     uint64_t owner, int create,
                                                     int removing) {
  struct registration_request req = {0};
  pthread_mutex_lock(&registrations_lock);
  req.token = gw_registration_find(registrations, env, cls, same_class);
  if (req.token || !create) {
    return req;
  }

  pthread_mutex_unlock(&registrations_lock);
  req.spare = (*env)->NewWeakGlobalRef(env, cls);
  pthread_mutex_lock(&registrations_lock);
  if (!req.spare) {
    return req;
  }

  req.token = gw_registration_find(registrations, env, cls, same_class);
  if (req.token) {
    return req;
  }
  if (!registrations) {
    registrations = fh_slot_create(sizeof(struct gw_registration),
                                   _Alignof(struct gw_registration), 0,
                                   GW_REGISTRATION_INITIAL_CAPACITY);
  }
  req.token = gw_registration_insert(registrations, owner, req.spare, removing);
  if (req.token) {
    req.created = 1;
    req.spare = NULL;
  }
  return req;
}

static void drop_class_weak(JNIEnv *env, jweak weak) {
  if (weak) {
    (*env)->DeleteWeakGlobalRef(env, weak);
  }
}

static uint64_t own_registration(JNIEnv *env, jclass cls, uint64_t module,
                                 enum fb_failure *failure) {
  struct registration_request req = lock_registration(env, cls, module, 1, 0);
  struct gw_registration *record = gw_slot_get(registrations, req.token);
  *failure = FB_FAILURE_MEMORY;
  if (record && !req.created && !gw_registration_update(record, module)) {
    *failure = FB_FAILURE_STATE;
    req.token = 0;
  }
  pthread_mutex_unlock(&registrations_lock);
  drop_class_weak(env, req.spare);
  return req.token;
}

static void finish_registration(JNIEnv *env, uint64_t token, int published) {
  pthread_mutex_lock(&registrations_lock);
  jweak weak = gw_registration_publish(registrations, token, published);
  pthread_mutex_unlock(&registrations_lock);
  drop_class_weak(env, weak);
}

static jclass promote_class(JNIEnv *env, jweak weak) {
  return (jclass)(*env)->NewLocalRef(env, weak);
}

static int exception_pending(JNIEnv *env) {
  return (*env)->ExceptionCheck(env);
}

static int unbind_class(JNIEnv *env, jclass cls) {
  return (*env)->UnregisterNatives(env, cls);
}

static void drop_class_local(JNIEnv *env, jclass cls) {
  (*env)->DeleteLocalRef(env, cls);
}

static jweak finish_unbind(uint64_t token, int safe) {
  pthread_mutex_lock(&registrations_lock);
  jweak weak = gw_registration_finish(registrations, token, safe);
  pthread_mutex_unlock(&registrations_lock);
  return weak;
}

static const struct gw_unbind_ops unbind_ops = {
    .promote = promote_class,
    .pending = exception_pending,
    .unbind = unbind_class,
    .drop_local = drop_class_local,
    .finish = finish_unbind,
    .drop_weak = drop_class_weak,
};

int release_registrations(JNIEnv *env, uint64_t module) {
  for (;;) {
    pthread_mutex_lock(&registrations_lock);
    uint64_t token = gw_slot_index_candidate(registrations, 0, module, 0);
    struct gw_registration *record = gw_slot_get(registrations, token);
    jweak weak = record && gw_registration_claim(record) ? record->clazz : NULL;
    pthread_mutex_unlock(&registrations_lock);
    if (!token) {
      return JNI_OK;
    }
    if (!weak ||
        gw_registration_unbind(env, token, weak, NULL, &unbind_ops) != JNI_OK) {
      atomic_fetch_add(&gw_host_bridge->errors, 1);
      return JNI_ERR;
    }
  }
}

jint fh_unregister(struct host_context *c, jclass cls) {
  JNIEnv *env = c->env;
  if (!cls) {
    fh_throw(env, FB_FAILURE_ARGUMENT, "UnregisterNatives requires a class");
    return JNI_ERR;
  }

  struct registration_request req =
      lock_registration(env, cls, 0, !c->unloading_module, 1);
  struct gw_registration *record = gw_slot_get(registrations, req.token);
  uint64_t owner = record ? record->module : 0;
  int unload = c->unloading_module && c->module == c->unloading_module &&
               owner == c->unloading_module && !gw_dlopen_is_quarantined();
  int borrowed = 0;
  int claimed = req.created;
  if (record && !req.created && (!c->module || c->module == owner) &&
      (!c->unloading_module || unload)) {
    borrowed = !unload && owner && gw_loader_scope_enter(owner);
    claimed = (unload || borrowed) && gw_registration_claim(record);
  }
  jweak weak = claimed ? record->clazz : NULL;
  pthread_mutex_unlock(&registrations_lock);
  drop_class_weak(env, req.spare);

  jint result = JNI_ERR;
  if (!claimed) {
    fh_throw(
        env,
        req.token || c->unloading_module ? FB_FAILURE_STATE : FB_FAILURE_MEMORY,
        req.token || c->unloading_module
            ? "Native class mutation is busy or belongs to another module"
            : "Cannot reserve native class unregister");
  } else {
    result = gw_registration_unbind(env, req.token, weak, cls, &unbind_ops);
    if (result != JNI_OK && owner) {
      c->unload_unbind_failed = unload;
      gw_dlopen_quarantine();
      atomic_fetch_add(&gw_host_bridge->errors, 1);
      fh_throw(env, FB_FAILURE_STATE,
               "Native unregister failed; discard process");
    }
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
                           struct gw_registration_batch *batch, jint n,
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

  JNINativeMethod *methods = batch->methods;
  struct binding **fresh = batch->bindings;
  int fresh_count = 0;
  pthread_mutex_lock(&bindings_lock);
  for (int i = 0; i < n; i++) {
    int created = 0, status = GW_BINDING_ARGUMENT;
    const char *sig = methods[i].signature;
    struct binding *b = NULL;
    if (sig && methods[i].name && methods[i].name[0] && methods[i].fnPtr) {
      b = binding_get(owner, (uintptr_t)methods[i].fnPtr, &batch->origins[i],
                      sig, &created, &status);
    }
    if (!b) {
      while (fresh_count) {
        binding_discard(fresh[--fresh_count]);
      }
      pthread_mutex_unlock(&bindings_lock);
      finish_registration(c->env, registration, 0);
      if (status == GW_BINDING_MEMORY) {
        fh_throw(c->env, FB_FAILURE_MEMORY, "Cannot allocate native binding");
      } else if (status == GW_BINDING_LIMIT) {
        fh_throw(c->env, FB_FAILURE_ARGUMENT,
                 "Guest JNI descriptor exceeds VM limits");
      } else if (status == GW_BINDING_ARGUMENT) {
        fh_throw(c->env, FB_FAILURE_ARGUMENT, "Invalid JNI native method");
      } else if (!(*c->env)->ExceptionCheck(c->env)) {
        jclass ex =
            (*c->env)->FindClass(c->env, "java/lang/UnsatisfiedLinkError");
        if (ex) {
          (*c->env)->ThrowNew(c->env, ex, "Cannot prepare native binding");
          (*c->env)->DeleteLocalRef(c->env, ex);
        }
      }
      return JNI_ERR;
    }
    if (created) {
      fresh[fresh_count++] = b;
    }
    methods[i].fnPtr = b->code;
  }
  binding_expose(owner);
  pthread_mutex_unlock(&bindings_lock);

  /* A VM may install a prefix before reporting failure. Once passed to the
     VM these closures stay owned by the module, even on JNI_ERR. */
  jint result = (*c->env)->RegisterNatives(c->env, cls, methods, n);
  finish_registration(c->env, registration, 1);
  if (result != JNI_OK) {
    fh_throw(c->env, FB_FAILURE_STATE, "VM rejected native registration");
  }
  return result;
}

struct registration_code_request {
  struct host_context *context;
  jclass cls;
  struct gw_registration_batch *batch;
  jint count;
};

static jint publish_registration(void *payload, uint64_t owner) {
  struct registration_code_request *request = payload;
  return register_owned(request->context, request->cls, request->batch,
                        request->count, owner);
}

static jint refuse_registration(void *payload,
                                enum gw_registration_code_refusal reason) {
  struct registration_code_request *request = payload;
  const char *message = reason == GW_REGISTRATION_NO_OWNER
                            ? "Native registration needs a live owner and "
                              "retained code"
                            : "Native code provider is retiring";
  fh_throw(request->context->env, FB_FAILURE_STATE, message);
  return JNI_ERR;
}

static const struct gw_registration_code_ops registration_code_ops = {
    .enter = gw_loader_scope_enter,
    .leave = gw_loader_scope_leave,
    .publish = publish_registration,
    .refuse = refuse_registration,
};

_Static_assert(sizeof(struct fb_code_origin) == 24 &&
                   offsetof(struct fb_code_origin, serial) == 0 &&
                   offsetof(struct fb_code_origin, module) == 8 &&
                   offsetof(struct fb_code_origin, retention) == 16 &&
                   FB_CODE_UNKNOWN == 0 && FB_CODE_DEPENDENCY == 1 &&
                   FB_CODE_INDEPENDENT == 2 && GW_REGISTRATION_NO_OWNER == 0 &&
                   GW_REGISTRATION_PROVIDER_RETIRING == 1,
               "Zig code origin ABI");

jint fh_register(struct host_context *c, jclass cls,
                 const JNINativeMethod *methods, jint n) {
  if (!cls || (n && !methods)) {
    fh_throw(c->env, FB_FAILURE_ARGUMENT,
             "RegisterNatives requires a class and method array");
    return JNI_ERR;
  }

  struct gw_registration_batch batch;
  int status = gw_registration_batch_allocate(n, calloc, &batch);
  if (status == GW_REGISTRATION_BATCH_COUNT) {
    fh_throw(c->env, FB_FAILURE_ARGUMENT,
             "RegisterNatives count exceeds JVM class method limits");
    return JNI_ERR;
  }
  if (status == GW_REGISTRATION_BATCH_MEMORY) {
    fh_throw(c->env, FB_FAILURE_MEMORY, "Cannot allocate native registration");
    return JNI_ERR;
  }
  if (!n) {
    return JNI_OK;
  }

  /* Snapshot once, then reuse this table for the VM trampolines. No
     binding is published before all owner and provider checks succeed. */
  memcpy(batch.methods, methods, (size_t)n * sizeof(*methods));
  struct fb_registration_origins query = {batch.methods, batch.origins, n};
  jvalue args[] = {{.l = (jobject)&query}};
  struct registration_code_request request = {c, cls, &batch, n};
  fh_command(c, FB_REGISTRATION_ORIGINS, 0, NULL, args);
  jint result = c->command_error
                    ? refuse_registration(&request, GW_REGISTRATION_NO_OWNER)
                    : gw_registration_with_code_scopes(
                          &request, c->module, batch.origins, (size_t)n,
                          &registration_code_ops);
  free(batch.origins);
  return result;
}
