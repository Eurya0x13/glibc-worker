#define _GNU_SOURCE
#include <jni.h>
#include <errno.h>
#include <ffi.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "full_bridge.h"
#include "guest_internal.h"
#include "jni_vm_adapter.h"
#include "jni_capabilities.h"
#if GW_DIRECT_HANDOFF
#include "domain_transport.h"
#endif

struct full_bridge *G;
__thread int gid = -1;
JavaVM fg_vm;
static jint guest_jni_version;

struct fg_extended_table {
  struct JNINativeInterface base;
  jobject (*GetModule)(JNIEnv *, jclass);
  jboolean (*IsVirtualThread)(JNIEnv *, jobject);
  jlong (*GetStringUTFLengthAsLong)(JNIEnv *, jstring);
};

_Static_assert(offsetof(struct fg_extended_table, GetModule) ==
                   GW_JNI_SLOT_MODULE * sizeof(void *) &&
                   offsetof(struct fg_extended_table, IsVirtualThread) ==
                   GW_JNI_SLOT_VIRTUAL * sizeof(void *) &&
                   offsetof(struct fg_extended_table, GetStringUTFLengthAsLong) ==
                   GW_JNI_SLOT_UTF_LENGTH_LONG * sizeof(void *) &&
                   sizeof(struct fg_extended_table) == GW_JNI_MAX_SLOTS * sizeof(void *),
               "Guest JNI extension table layout");

static const struct fg_extended_table fg_table;
#ifdef GW_JNI_BORROWED_SERVICE
__thread struct gw_guest_env_box fg_env_box;
const void *fg_guest_entries(void) { return &fg_table; }
#else
__thread struct gw_guest_env_box fg_env_box = {.env = &fg_table.base};
#endif

#ifdef GW_JNI_BORROWED_SERVICE
static __thread JNIEnv *peer_env;

static int prepare_peer(struct fb_context *c, const JavaVMAttachArgs *args) {
  pthread_attr_t attr;
  void *base;
  size_t size;
  if (pthread_getattr_np(pthread_self(), &attr)) return JNI_ERR;
  int rc = pthread_attr_getstack(&attr, &base, &size);
  pthread_attr_destroy(&attr);
  if (rc) return JNI_ERR;
  uintptr_t low = (uintptr_t)base, here = (uintptr_t)&attr;
  if (!low || size > UINTPTR_MAX - low || ((low | size) & 15) ||
      here < low || here >= low + size) return JNI_ERR;
  c->peer.low = low;
  c->peer.high = low + size;
  c->peer.tp = gw_guest_tp();
  c->peer.entries = fg_guest_entries();
  c->peer.name = args ? args->name : NULL;
  c->peer.group = args ? args->group : NULL;
  return JNI_OK;
}
#endif

JNIEnv *fg_entry_env(void) {
#ifdef GW_JNI_BORROWED_SERVICE
  return fg_env_box.dctx ? fg_env_box.dctx->guest_env : peer_env;
#else
  return &fg_env;
#endif
}

/* The VM validated its real JNIEnv before selecting this GNU entry. The
 * carrier state lives in GNU TLS and cannot be derived from the JVM handle. */
#if GW_DIRECT_HANDOFF && !FB_TRACK_JNI_HITS
static inline const struct gw_guest_env_box *fg_current(JNIEnv *env) {
  return env && env == fg_entry_env() ? &fg_env_box : NULL;
}
#endif

__thread uint64_t gmodule;
#if GW_RPC_PROFILE
_Thread_local struct gw_rpc_row *gw_rpc_current
    __attribute__((visibility("hidden")));
_Thread_local struct gw_rpc_scope *gw_rpc_scope_current
    __attribute__((visibility("hidden")));

extern int gw_guest_profile_prepare(_Atomic(uintptr_t) *, size_t);
extern struct gw_rpc_row *gw_guest_profile_row(const _Atomic(uintptr_t) *);

/* The context slot outlives individual attachments and owns its row. */
int fg_profile_prepare(struct fb_context *context) {
  return gw_guest_profile_prepare(&context->guest_metrics,
                                  sizeof(struct gw_rpc_row));
}

int fg_profile_enter(struct fb_context *context) {
  struct gw_rpc_row *row = gw_guest_profile_row(&context->guest_metrics);
  if (!row || gw_rpc_current || gw_rpc_scope_current ||
      !atomic_load_explicit(&context->host_metrics, memory_order_acquire)) {
    return EPROTO;
  }

  gw_rpc_current = row;
  return 0;
}

void fg_profile_leave(void) {
  gw_rpc_scope_current = NULL;
  gw_rpc_current = NULL;
}

static struct gw_rpc_stage_cost guest_clock_floor;

struct gw_handoff_row *gw_rpc_peer_handoff(unsigned context) {
  struct fb_context *c = fb_context_at(G, (int)context);
  struct gw_rpc_row *row =
      c ? (void *)atomic_load_explicit(&c->host_metrics, memory_order_acquire)
        : NULL;
  return row ? &row->handoff : NULL;
}

static int metrics_connect(void) {
  struct fb_context *owner = fb_context_at(G, 0);
  struct fb_call *hello = &owner->call[0];

  if (hello->op != FB_RPC_PROFILE_HELLO ||
      hello->args[0].j != GW_RPC_METRICS_ABI ||
      hello->args[1].j != (jlong)sizeof *G || hello->args[2].j != FB_CONTEXTS ||
      hello->args[3].j != GW_RPC_SPIN_NS ||
      hello->args[4].j != (jlong)sizeof(struct gw_rpc_row) ||
      hello->args[5].j != GW_RPC_BREAKDOWN_ABI || !hello->args[9].j ||
      (uintptr_t)hello->args[9].j !=
          atomic_load_explicit(&owner->host_metrics, memory_order_acquire)) {
    dprintf(2,
            "RPC_PROFILE_MISMATCH Guest requires matching Host/context/spin "
            "layout\n");
    return EPROTO;
  }

  int error = fg_profile_prepare(owner);
  if (!error) {
    error = fg_profile_enter(owner);
  }
  if (error) {
    return error;
  }

  gw_rpc_calibrate(&guest_clock_floor);
  hello->args[6].j = (jlong)(uintptr_t)&guest_clock_floor;
  hello->result.j = (jlong)(uintptr_t)gw_rpc_current;
  hello->error = FB_RPC_PROFILE_ACK;
  return 0;
}
#endif
/* A synchronous callback keeps the Guest argument array (or va_copy) live
   until the VM returns. Paired GNU threads, token mode and instrumentation
   still use the ordinary transport. */
static inline jvalue fg_invoke(JNIEnv *env, int api, const jvalue *args,
                               unsigned count, size_t slot, char result) {
#if GW_DIRECT_HANDOFF && defined(__aarch64__) && !FB_TRACK_JNI_HITS
  const struct gw_guest_env_box *ge = fg_current(env);
  if (ge) {
    const struct gw_host_callout_table *co = ge->callout;
    if (co && ge->depth >= 0 && ge->owner_tp == gw_guest_tp() &&
        ge->dctx->vm_callout) {
      struct jni_domain_context *ctx = ge->dctx;
      /* Keep va_start on the original stack. AAPCS64 passes a va_list
         indirectly, so its address can occupy the final argument register
         just like a jvalue pointer. Use the same typed V/A adapter as the VM. */
      const void *fn = (const void *)co->vm_slots[slot].arg5;
      uintptr_t a = (uintptr_t)args[0].l, b = (uintptr_t)args[1].l;
      uintptr_t c = (uintptr_t)args[2].l;
      uintptr_t d = count == 4 ? (uintptr_t)args[3].l : 0;
      if (result == 'f')
        return (jvalue){.f = gw_call_host_f(co, ctx, a, b, c, d, fn)};
      if (result == 'd')
        return (jvalue){.d = gw_call_host_d(co, ctx, a, b, c, d, fn)};
      return (jvalue){.j = (jlong)gw_call_host(co, ctx, a, b, c, d, fn)};
    }
  }
#else
  (void)slot;
  (void)result;
#endif
  return fg_rpc(env, api, args, count);
}

#include "generated/guest-jni.inc"

static int version_ok(jint v) {
  return gw_jni_accepts(guest_jni_version, v);
}

static jint fg_getenv(JavaVM *vm, void **env, jint version) {
  (void)vm;
  if (G) {
    fb_record_hit(G, fb_context_at(G, gid), 233);
  }

  if (!env) {
    return JNI_ERR;
  }
  *env = NULL;
  if (!version_ok(version)) {
    return JNI_EVERSION;
  }
  if (gid < 0) {
    return JNI_EDETACHED;
  }

  *env = fg_entry_env();
  return JNI_OK;
}

static jint fg_attach_common(JavaVM *vm, JNIEnv **env, void *opaque,
                             int daemon) {
  (void)vm;
  if (G) {
    fb_record_hit(G, fb_context_at(G, gid), daemon ? 234 : 231);
  }
  if (!env) {
    return JNI_ERR;
  }
  *env = NULL;
  if (!G) {
    return JNI_ERR;
  }
  JavaVMAttachArgs *args = opaque;
  if (args && !version_ok(args->version)) {
    return JNI_EVERSION;
  }

  if (gid >= 0) {
    *env = fg_entry_env();
    return JNI_OK;
  }
#ifndef GW_JNI_BORROWED_SERVICE
  if (args && args->group) return JNI_ERR;
#endif

  struct fb_context *c;
  int i = fb_reserve_context(G, &c);
  if (i >= 0) {
#if GW_RPC_PROFILE
    if (fg_profile_prepare(c)) {
      atomic_store_explicit(&c->state, FB_FREE, memory_order_release);
      return JNI_ENOMEM;
    }
    /* The Host helper publishes its row when it receives this attach. */
    gw_rpc_current = gw_guest_profile_row(&c->guest_metrics);
#endif
    fb_context_reset(c);
    c->origin = 1;
    c->daemon = daemon;
    c->guest_tid = (int)syscall(SYS_gettid);
#ifdef GW_JNI_BORROWED_SERVICE
    if (prepare_peer(c, args) != JNI_OK) {
      atomic_store_explicit(&c->state, FB_FREE, memory_order_release);
      return JNI_ERR;
    }
#else
    if (args && args->name) {
      snprintf(c->name, sizeof c->name, "%s", args->name);
    }
#endif

    atomic_store_explicit(&c->state, FB_GUEST_ATTACH, memory_order_release);
    fb_event_notify(&G->host_control);
    for (;;) {
      uint32_t observed = fb_event_sample(&c->guest_event);
      int attached = atomic_load_explicit(&c->state, memory_order_acquire);
      if (attached == FB_RUNNING) {
        break;
      }
      if (attached == FB_ATTACH_FAILED) {
        jint result = c->attach_result != JNI_OK ? c->attach_result : JNI_ERR;
#if GW_RPC_PROFILE
        /* Retire the writer before the controller can recycle this
         * slot. The final control wake has no context metrics row. */
        fg_profile_leave();
#endif
        atomic_store_explicit(&c->guest_done, 1, memory_order_release);
        fb_event_notify(&G->host_control);
        return result; /* guest_done permits immediate slot reuse. */
      }
      fb_event_wait(&c->guest_event, observed);
    }

#ifdef GW_JNI_BORROWED_SERVICE
    peer_env = c->peer.public_env;
#endif
    gid = i;
    gdepth = 0;
    *env = fg_entry_env();
    return JNI_OK;
  }
  return JNI_ENOMEM;
}

static jint fg_attach(JavaVM *vm, JNIEnv **env, void *args) {
  return fg_attach_common(vm, env, args, 0);
}

static jint fg_attach_daemon(JavaVM *vm, JNIEnv **env, void *args) {
  return fg_attach_common(vm, env, args, 1);
}

static jint fg_detach(JavaVM *vm) {
  (void)vm;
  if (G) {
    fb_record_hit(G, fb_context_at(G, gid), 232);
  }
  if (gid < 0) {
    return JNI_OK;
  }
  struct fb_context *c = fb_context_at(G, gid);
  if (!c->origin || gdepth) {
    return JNI_ERR;
  }

  atomic_store(&c->closing, 1);
  fb_event_notify(&c->host_event);
  for (;;) {
    uint32_t observed = fb_event_sample(&c->guest_event);
    if (atomic_load_explicit(&c->host_done, memory_order_acquire)) {
      break;
    }
    fb_event_wait(&c->guest_event, observed);
  }

#if GW_RPC_PROFILE
  /* guest_done permits immediate slot reuse by an unrelated thread. Do not
   * update that slot's counters after publishing it, including the wake. */
  fg_profile_leave();
#endif
  jint result = c->attach_result;
#ifdef GW_JNI_BORROWED_SERVICE
  peer_env = NULL;
#endif
  gid = -1;
  atomic_store_explicit(&c->guest_done, 1, memory_order_release);
  fb_event_notify(&G->host_control);
  return result;
}

static jint fg_destroy(JavaVM *vm) {
  (void)vm;
  if (G) {
    fb_record_hit(G, fb_context_at(G, gid), 230);
  }
  return JNI_ERR;
}

static const struct JNIInvokeInterface fg_vm_table = {
    .DestroyJavaVM = fg_destroy,
    .AttachCurrentThread = fg_attach,
    .DetachCurrentThread = fg_detach,
    .GetEnv = fg_getenv,
    .AttachCurrentThreadAsDaemon = fg_attach_daemon};
JavaVM fg_vm = &fg_vm_table;

void fg_pump(void) {
  if (gid < 0 || gdepth < 0) {
    return;
  }

  struct fb_call *call = fb_call_at(fb_context_at(G, gid), gdepth);
  if (call) {
    fg_execute(call);
  }
}

int full_guest_start(struct full_bridge *bridge, int version) {
  if (version < JNI_VERSION_1_6 ||
      !gw_jni_accepts(GW_JNI_MAX_VERSION, version) || !bridge) {
    return EPROTO;
  }

  G = bridge;
  guest_jni_version = version;

#if GW_RPC_PROFILE
  int error = metrics_connect();
  if (error) {
    return error;
  }
#endif

  gid = 0;
  gdepth = 0;
  fb_context_at(G, 0)->guest_tid = (int)syscall(SYS_gettid);
  return 0;
}

void full_guest_poll(void) {
  fg_pump();
}
