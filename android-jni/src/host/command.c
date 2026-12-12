#include <stdio.h>
#include <string.h>
#include "host_internal.h"
#include "command_frame.h"
#include "dlopen_backend.h"
#include "typed_native.h"
#ifdef GW_DOMAIN_JNI
#include "domain_runtime.h"
#include "direct_handoff.h"
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal.h"
#include "domain_unwind.h"
extern int gw_domain_host_active(void);
extern void gw_domain_abort_call(struct fb_call *, int);
#endif

_Static_assert(FB_SYMBOL_CAPACITY == GW_LOADER_SYMBOL_CAPACITY,
               "Loader and JNI symbol fields must agree");

__attribute__((noinline, cold)) static void throw_native_error(
    struct host_context *c, int error) {
  /* FindClass may re-enter this carrier and replace the shared diagnostic. */
  char diagnostic[sizeof c->diagnostic];
  const size_t length = strlen(c->diagnostic) + 1;
  memcpy(diagnostic, c->diagnostic, length);
  fh_throw(c->env, FB_FAILURE_STATE,
           diagnostic[0] ? diagnostic : "Guest native invocation failed");
  c->command_error = error;
  memcpy(c->diagnostic, diagnostic, length);
}

/* Post one fb_call at the current nesting depth and block for its reply.
   Re-entrant by design: a native call may re-enter Java and issue deeper
   commands, each on its own stable call slot, growing on demand. While blocked
   the thread pumps its own inbound JNI callbacks via full_host_poll, so the
   Guest is never stalled waiting on this thread. No failure escapes as a C
   return code: every failed path records c->command_error with c->diagnostic
   text (plus the typed Java error where the caller must observe one), leaving
   the rollback decision to the caller. */
static jvalue run_command(struct host_context *c, int op, uintptr_t fn,
                          const char *symbol, const struct gw_jni_plan *plan,
                          const jvalue *args, size_t count, uint32_t shape) {
  jvalue zero = {0};

  c->command_error = 0;
  c->diagnostic[0] = 0;
  if (gw_dlopen_is_quarantined()) {
    c->command_error = GW_E_QUARANTINED;
    snprintf(c->diagnostic, sizeof c->diagnostic,
             "Guest bridge quarantined; discard process");
    fh_throw(c->env, FB_FAILURE_STATE, c->diagnostic);
    return zero;
  }

  size_t symbol_length = symbol ? strnlen(symbol, FB_SYMBOL_CAPACITY) : 0;
  if (symbol_length == FB_SYMBOL_CAPACITY) {
    snprintf(c->diagnostic, sizeof c->diagnostic,
             "Guest symbol exceeds bridge capacity");
    c->command_error = GW_E_CAPACITY;
    fh_throw(c->env, FB_FAILURE_ARGUMENT, c->diagnostic);
    atomic_fetch_add(&gw_host_bridge->errors, 1);
    return zero;
  }

  struct fb_context *w = fb_context_at(gw_host_bridge, c->id);
  const int index = c->depth;
  struct fb_call *r = NULL;
  if (!c->emergency && index >= 0 && index < INT_MAX - 1 && w &&
      fb_ensure_frame(w, index + 1)) {
    r = fb_call_at(w, index);
  }
  if (!r) {
    c->command_error = GW_E_CAPACITY;
    snprintf(c->diagnostic, sizeof c->diagnostic,
             "Cannot grow Host bridge frames");
    fh_throw(c->env, FB_FAILURE_MEMORY, c->diagnostic);
    atomic_fetch_add(&gw_host_bridge->errors, 1);
    return zero;
  }

#ifdef GW_DOMAIN_JNI
  /* The loader transport wraps operations that mutate ELF images in an
   * exclusive scope. Native calls and symbol queries can share the gate. */
  if (gw_domain_call_begin(w)) {
    c->command_error = GW_E_BUSY;
    snprintf(c->diagnostic, sizeof c->diagnostic,
             "Guest loader transaction is active");
    fh_throw(c->env, FB_FAILURE_STATE, c->diagnostic);
    return zero;
  }
#endif
  GW_RPC_SCOPE(boundary, GW_RPC_STAGE_COUNT, -1);
#if GW_RPC_PROFILE
  struct gw_rpc_token metrics =
      fb_native_operation(op) ? gw_rpc_begin() : (struct gw_rpc_token){0};
#endif

  GW_RPC_SCOPE(pack, GW_RPC_HOST_COMMAND_PACK, -1);
#ifdef GW_DOMAIN_NONLOCAL
  int recover = gw_domain_host_active();
  uint64_t publication_mask = recover ? gw_nonlocal_mask_block() : 0;
#endif
#ifdef GW_DOMAIN_JNI
  if (fb_mutates_guest_tls(op)) {
    r->tls_epoch = gw_domain_loader_epoch();
  }
#endif

  const struct gw_command_input input = {.plan = plan,
                                         .symbol = symbol,
                                         .arguments = args,
                                         .argument_count = count,
                                         .symbol_length = symbol_length,
                                         .module = c->module,
                                         .function = fn,
                                         .shape = shape,
                                         .operation = op};
#if GW_DIRECT_HANDOFF
  extern int gw_domain_command_direct(struct host_context *, struct fb_call *);
  if (gw_domain_host_active()) {
    gw_host_command_push_direct(r, &c->depth, &input);
    gw_domain_command_direct(c, r);
  } else {
    const int seq = gw_host_command_push(r, &c->depth, &input);
    atomic_store_explicit(&r->request, seq, memory_order_release);
    struct fb_event *event = &w->host_event;
    fb_event_notify(&w->guest_event);
    while (atomic_load_explicit(&r->response, memory_order_acquire) != seq) {
      uint32_t observed = fb_event_sample(event);
      full_host_poll();
      if (atomic_load_explicit(&r->response, memory_order_acquire) == seq) {
        break;
      }
#if GW_RPC_READY_POLL
      fb_event_wait_active_response(event, observed, &r->response, seq);
#else
      fb_event_wait_active(event, observed);
#endif
    }
  }
#else
  const int seq = gw_host_command_push(r, &c->depth, &input);
#if GW_RPC_PROFILE
  unsigned handoff_depth = (unsigned)index;
  if (fb_native_operation(op) && handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_begin(&gw_rpc_current->handoff, handoff_depth);
  }
#endif
  atomic_store_explicit(&r->request, seq, memory_order_release);
  struct fb_event *event = &w->host_event;
  GW_RPC_SCOPE_END(pack);
#ifdef GW_DOMAIN_NONLOCAL
  struct gw_nonlocal_scope unwind;
  int transferred = 0;
  if (recover) {
    if (sigsetjmp(unwind.landing, 0) == 0) {
      gw_nonlocal_enter(&unwind);
      GW_UNWIND_POINT(GW_UNWIND_COMMAND_PUBLISHED);
      gw_nonlocal_mask_restore(publication_mask);
    } else {
      transferred = 1;
      gw_domain_abort_call(r, seq);
    }
  }
  if (!transferred) {
#endif
#ifdef GW_DOMAIN_JNI
    extern int gw_domain_command(struct host_context *, struct fb_call *, int);
    if (!gw_domain_command(c, r, seq)) {
#endif
      fb_event_notify(&w->guest_event);

      /* A final response implies that synchronous reverse JNI calls have
         already returned. Avoid polling their slots again on the completed
         path. Keep sample-before-pump and the second response check: a callback
         can complete this command while the pump runs, and its notification
         must not be lost. The Guest pump is different: it also services owner
         lifecycle work. */
      while (atomic_load_explicit(&r->response, memory_order_acquire) != seq) {
        uint32_t observed = fb_event_sample(event);
        full_host_poll();
        if (atomic_load_explicit(&r->response, memory_order_acquire) == seq) {
          break;
        }
#if GW_RPC_READY_POLL
        fb_event_wait_active_response(event, observed, &r->response, seq);
#else
    fb_event_wait_active(event, observed);
#endif
      }
#ifdef GW_DOMAIN_JNI
    }
#endif

#ifdef GW_DOMAIN_NONLOCAL
  }
  if (recover && !transferred) {
    GW_UNWIND_POINT(GW_UNWIND_COMMAND_FINISHED);
  }
  uint64_t cleanup_mask = recover ? gw_nonlocal_mask_block() : 0;
#endif

#if GW_RPC_PROFILE
  if (fb_native_operation(op) && handoff_depth < GW_HANDOFF_DEPTH) {
    gw_handoff_finish(&gw_rpc_current->handoff, handoff_depth,
                      (struct gw_handoff_record){.function = fn,
                                                 .module = c->module,
                                                 .api = UINT64_MAX,
                                                 .context = (unsigned)c->id,
                                                 .depth = handoff_depth,
                                                 .host_tid = w->host_tid,
                                                 .guest_tid = w->guest_tid,
                                                 .request = (unsigned)seq});
  }
#endif
#endif

  GW_RPC_SCOPE(finish, GW_RPC_HOST_COMMAND_FINISH, -1);
  const struct gw_command_reply reply =
      gw_host_command_pop(r, &c->depth, index, c->diagnostic);
  int error = reply.error;
#ifdef GW_DOMAIN_JNI
  if (error == GW_DOMAIN_ELF_UNCERTAIN) {
    gw_dlopen_quarantine();
    error = GW_E_QUARANTINED;
  }
#endif
  c->command_error = error;
  if (error && fb_native_operation(op)) {
    throw_native_error(c, error);
  }
  GW_RPC_SCOPE_END(finish);
#if GW_RPC_PROFILE
  gw_rpc_end(metrics);
#endif
  GW_RPC_SCOPE_END(boundary);
#ifdef GW_DOMAIN_NONLOCAL
  if (recover) {
    gw_nonlocal_leave(&unwind);
    gw_nonlocal_mask_restore(cleanup_mask);
  }
#endif
#ifdef GW_DOMAIN_JNI
  gw_domain_call_end();
#endif
  return reply.value;
}

jvalue fh_command(struct host_context *c, int op, uintptr_t fn, const char *sig,
                  jvalue *args) {
  if (op == FB_NATIVE) {
    struct gw_jni_plan plan;
    int status = gw_jni_parse(sig, &plan);
    if (status != GW_JNI_VALID) {
      c->command_error =
          status == GW_JNI_CAPACITY ? GW_E_CAPACITY : GW_E_ARGUMENT;
      snprintf(c->diagnostic, sizeof c->diagnostic, "%s",
               status == GW_JNI_CAPACITY
                   ? "Guest JNI descriptor exceeds VM limits"
                   : "Invalid Guest JNI descriptor");
      fh_throw(c->env, FB_FAILURE_ARGUMENT, c->diagnostic);
      atomic_fetch_add(&gw_host_bridge->errors, 1);
      return (jvalue){0};
    }

    return run_command(c, op, fn, NULL, &plan, args, (size_t)plan.count + 1,
                       GW_NATIVE_FFI);
  }

  return run_command(c, op, fn, sig, NULL, args, 1, GW_NATIVE_FFI);
}

jvalue fh_native_command(struct host_context *c, const struct binding *b,
                         const jvalue *args) {
  int op = b->native_shape == GW_NATIVE_FFI ? FB_NATIVE : FB_NATIVE_TYPED;
  const struct gw_jni_plan *plan = &b->ffi->plan;
  return run_command(c, op, b->guest, NULL, plan, args,
                     (size_t)plan->count + 1, b->native_shape);
}
