/* Independent emergency RPC remains usable when dynamic frame growth fails. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "guest_internal.h"
#include "direct_handoff.h"
#include "generated/guest-policy.inc"
#if defined(GW_DOMAIN_JNI) || defined(GW_DOMAIN_NONLOCAL)
extern int gw_domain_guest_active(void);
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal-mask.h"
#include "domain_jump.h"
extern uint64_t gw_domain_rpc_return_mask(uint64_t);
#endif

/* Accept the private dispatch argument and our own public VM environment.
 * A function cached on an independently attached GNU thread may receive
 * the public environment directly. Never interpret its storage as a box. */
int fg_valid(JNIEnv *env) {
  return G && gid >= 0 && gid < fb_context_capacity(G) &&
         (env == &fg_env || env == fg_entry_env());
}

/* Publish a request and service any nested Host commands before its reply.
   The ordinary same-thread path hands the frame directly to its Host. The
   polling paths use rpc_top to find the active frame and restore the previous
   index on return. A negative slot selects the reserved emergency frame. */
static jvalue exchange(int api, const jvalue *args, unsigned count, int slot) {
  jvalue zero = {0};
  uint64_t execution_mask = 0;
  (void)execution_mask;
#ifdef GW_DOMAIN_NONLOCAL
  int domain = gw_domain_guest_active();
  if (domain) {
    execution_mask = gw_nonlocal_mask_block();
  }
#endif
  GW_RPC_SCOPE(boundary, GW_RPC_STAGE_COUNT, -1);
#if GW_RPC_PROFILE
  struct gw_rpc_token metrics = gw_rpc_begin();
#endif

  GW_RPC_SCOPE(pack, GW_RPC_GUEST_RPC_PACK, -1);
  struct fb_context *context = fb_context_at(G, gid);
#if FB_TRACK_JNI_HITS
  if (api >= 0) {
    fb_record_hit(G, context, api);
  }
#endif
  struct fb_rpc *r = slot < 0 ? &context->emergency : fb_rpc_at(context, slot);
  int publish_top = slot >= 0;
#if defined(GW_DOMAIN_JNI) && !defined(GW_DOMAIN_NONLOCAL)
  /* A same-thread handoff carries the exact frame to Host dispatch. */
  publish_top = publish_top && !gw_domain_guest_active();
#endif
  int previous_top = 0;
  r->depth = slot;
  /* The generated JNI table uses zero to four slots. Keep those copies inline
     so shrinking a packet never adds a call to libc. */
  switch (count) {
    case 4:
      r->a[3] = args[3];
      __attribute__((fallthrough));
    case 3:
      r->a[2] = args[2];
      __attribute__((fallthrough));
    case 2:
      r->a[1] = args[1];
      __attribute__((fallthrough));
    case 1:
      r->a[0] = args[0];
      __attribute__((fallthrough));
    case 0:
      break;
    default:
      memcpy(r->a, args, count * sizeof *args);
      break;
  }
  r->module = gmodule;
  r->api = api;
  r->error = 0;
  r->result = zero;
  int seq = gw_rpc_next_sequence(
      atomic_load_explicit(&r->request, memory_order_relaxed));
#if GW_RPC_PROFILE
  if (slot >= 0 && (unsigned)slot < GW_HANDOFF_DEPTH) {
    gw_handoff_begin(&gw_rpc_current->handoff, (unsigned)slot);
  }
#endif
  if (publish_top) {
    previous_top =
        atomic_load_explicit(&context->rpc_top, memory_order_relaxed);
    atomic_store_explicit(&context->rpc_top, slot, memory_order_release);
  }
  atomic_store_explicit(&r->request, seq, memory_order_release);
  GW_RPC_SCOPE_END(pack);

#ifdef GW_DOMAIN_JNI
  extern int gw_domain_rpc(struct fb_rpc *, int, uint64_t);
  if (!gw_domain_rpc(r, seq, execution_mask)) {
#endif
    fb_event_notify(&fb_context_at(G, gid)->host_event);
    for (;;) {
      uint32_t observed = fb_event_sample(&fb_context_at(G, gid)->guest_event);
      fg_pump();
      if (atomic_load_explicit(&r->response, memory_order_acquire) == seq) {
        break;
      }
#if GW_RPC_READY_POLL
      fb_event_wait_active_response(&fb_context_at(G, gid)->guest_event,
                                    observed, &r->response, seq);
#else
    fb_event_wait_active(&fb_context_at(G, gid)->guest_event, observed);
#endif
    }
#ifdef GW_DOMAIN_JNI
  }
#endif
#if GW_RPC_PROFILE
  if (slot >= 0 && (unsigned)slot < GW_HANDOFF_DEPTH) {
    gw_handoff_finish(&gw_rpc_current->handoff, (unsigned)slot,
                      (struct gw_handoff_record){
                          .module = gmodule,
                          .api = (unsigned)api,
                          .context = (unsigned)gid,
                          .depth = (unsigned)slot,
                          .host_tid = fb_context_at(G, gid)->host_tid,
                          .guest_tid = fb_context_at(G, gid)->guest_tid,
                          .request = (unsigned)seq});
  }
#endif

#if GW_RPC_PROFILE
  gw_rpc_end(metrics);
#endif
  GW_RPC_SCOPE_END(boundary);
  if (publish_top) {
    atomic_store_explicit(&context->rpc_top, previous_top,
                          memory_order_release);
  }
#ifdef GW_DOMAIN_NONLOCAL
  if (domain) {
    /* A suspended RPC returns through its normal ownership/metrics cleanup
     * before a pending transfer abandons its caller. Do not jump directly
     * from a disjoint scratch stack over these bridge-owned frames. */
    gw_domain_rpc_finish();
    gw_nonlocal_mask_restore(gw_domain_rpc_return_mask(execution_mask));
  }
#endif
  return r->error ? fg_failure_result(api) : r->result;
}

/* Entry for the generated JNI table: validate the calling thread, then run
   one exchange at the current nesting depth. When the frame cannot grow,
   emergency APIs still go out on the reserved slot while ordinary ones report
   FB_FAILURE_MEMORY to the Host and return the canned failure value. */
jvalue fg_rpc(JNIEnv *env, int api, const jvalue *args, unsigned count) {
#if GW_DIRECT_HANDOFF
  if ((env == &fg_env || env == fg_entry_env()) && gdepth >= 0 && api >= 0 && api < FB_APIS) {
    struct fb_context *context = gw_domain_direct_context();
    if (context) {
      int depth = gdepth;
      struct fb_rpc *frame = depth < FB_DEPTH ? &context->rpc[depth]
                                              : (fb_ensure_frame(context, depth)
                                                     ? fb_rpc_at(context, depth)
                                                     : NULL);
      if (frame) {
        fb_record_hit(G, context, api);
        struct jni_domain_context *dctx = NULL;
        const struct gw_host_callout_table *co =
            gw_domain_direct_callout(&dctx);
        if (co) {
          frame->depth = depth;
          frame->module = gmodule;
          frame->api = api;
          frame->error = 0;
          frame->result = (jvalue){0};
          switch (count) {
            case 4:
              frame->a[3] = args[3];
              __attribute__((fallthrough));
            case 3:
              frame->a[2] = args[2];
              __attribute__((fallthrough));
            case 2:
              frame->a[1] = args[1];
              __attribute__((fallthrough));
            case 1:
              frame->a[0] = args[0];
              __attribute__((fallthrough));
            case 0:
              break;
            default:
              memcpy(frame->a, args, count * sizeof *args);
              break;
          }
          gw_call_host(co, dctx, (uintptr_t)frame, 0, 0, 0, co->generic_rpc);
          return frame->error ? fg_failure_result(api) : frame->result;
        }
        jvalue result;
        int error = gw_guest_direct_callback(frame, gmodule, api, depth, args,
                                             count, gw_domain_direct_yield,
                                             gw_domain_direct_resume, &result);
        return error ? fg_failure_result(api) : result;
      }
    }
  }
#endif

  if (!fg_valid(env)) {
    errno = EINVAL;
    if (G) {
      atomic_fetch_add(&G->errors, 1);
    }
    return fg_failure_result(
        api); /* No JNIEnv exists on an unattached thread. */
  }
  if (gdepth < 0) {
    errno = EOVERFLOW;
    atomic_fetch_add(&G->errors, 1);
    return fg_failure_result(api);
  }

  if (!fb_ensure_frame(fb_context_at(G, gid), gdepth)) {
    if (fg_emergency_api(api)) {
      return exchange(api, args, count, -1);
    }
    jvalue failure = {.i = FB_FAILURE_MEMORY};
    exchange(FB_RPC_REPORT_FAILURE, &failure, 1, -1);
    return fg_failure_result(api);
  }

  return exchange(api, args, count, gdepth);
}
