#define _GNU_SOURCE
#include <jni.h>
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
#include "protocol.h"
#include "full_bridge.h"
#include "guest_internal.h"
#include "jni_capabilities.h"

struct full_bridge *G;
__thread int gid = -1, gdepth;
JavaVM fg_vm;
static jint guest_jni_version;

struct fg_extended_table {
  struct JNINativeInterface base;
  jobject (*GetModule)(JNIEnv *, jclass);
};

static const struct fg_extended_table fg_table;
__thread JNIEnv fg_env = &fg_table.base;

__thread uint64_t gmodule;
#if GW_RPC_PROFILE
_Thread_local struct gw_rpc_row *gw_rpc_current
    __attribute__((visibility("hidden")));
_Thread_local struct gw_rpc_scope *gw_rpc_scope_current
    __attribute__((visibility("hidden")));

/* The context slot outlives individual attachments and owns its metrics. */
static struct gw_rpc_row *guest_metrics(struct fb_context *c) {
  uintptr_t value =
      atomic_load_explicit(&c->guest_metrics, memory_order_acquire);
  if (!value) {
    struct gw_rpc_row *fresh = calloc(1, sizeof *fresh);
    if (!fresh) {
      return NULL;
    }
    if (atomic_compare_exchange_strong_explicit(
            &c->guest_metrics, &value, (uintptr_t)fresh, memory_order_acq_rel,
            memory_order_acquire)) {
      value = (uintptr_t)fresh;
    } else {
      free(fresh);
    }
  }
  return (struct gw_rpc_row *)value;
}

static struct gw_rpc_stage_cost guest_clock_floor;

struct gw_handoff_row *gw_rpc_peer_handoff(unsigned context) {
  struct fb_context *c = fb_context_at(G, (int)context);
  struct gw_rpc_row *row =
      c ? (void *)atomic_load_explicit(&c->host_metrics, memory_order_acquire)
        : NULL;
  return row ? &row->handoff : NULL;
}

static void metrics_connect(struct shared *shared) {
  struct fb_call *hello = &fb_context_at(G, 0)->call[0];

  if (hello->op != FB_RPC_PROFILE_HELLO ||
      hello->args[0].j != GW_RPC_METRICS_ABI ||
      hello->args[1].j != (jlong)sizeof *G || hello->args[2].j != FB_CONTEXTS ||
      hello->args[3].j != GW_RPC_SPIN_NS ||
      hello->args[4].j != (jlong)sizeof(struct gw_rpc_row) ||
      hello->args[5].j != GW_RPC_BREAKDOWN_ABI || !hello->args[9].j) {
    dprintf(2,
            "RPC_PROFILE_MISMATCH Guest requires matching Host/context/spin "
            "layout\n");
    atomic_store_explicit(&shared->phase, -1, memory_order_release);
    syscall(SYS_exit, 93);
    __builtin_unreachable();
  }

  gw_rpc_calibrate(&guest_clock_floor);

  hello->args[6].j = (jlong)(uintptr_t)&guest_clock_floor;
  gw_rpc_current = guest_metrics(fb_context_at(G, 0));
  if (!gw_rpc_current) {
    atomic_store_explicit(&shared->phase, -1, memory_order_release);
    syscall(SYS_exit, 93);
    __builtin_unreachable();
  }
  hello->result.j = (jlong)(uintptr_t)gw_rpc_current;
  hello->error = FB_RPC_PROFILE_ACK;
  /* The owner's existing release/acquire phase-ready handshake publishes
   * this pointer. No request epoch is advanced; this is not an RPC. */
}
#endif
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

  *env = &fg_env;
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
    *env = &fg_env;
    return JNI_OK;
  }
  if (args && args->group) {
    return JNI_ERR; /* Explicitly unsupported non-null ThreadGroup. */
  }

  struct fb_context *c;
  int i = fb_reserve_context(G, &c);
  if (i >= 0) {
#if GW_RPC_PROFILE
    gw_rpc_current = guest_metrics(c);
    if (!gw_rpc_current) {
      atomic_store_explicit(&c->state, FB_FREE, memory_order_release);
      return JNI_ENOMEM;
    }
#endif
    fb_context_reset(c);
    c->origin = 1;
    c->daemon = daemon;
    c->guest_tid = (int)syscall(SYS_gettid);
    if (args && args->name) {
      snprintf(c->name, sizeof c->name, "%s", args->name);
    }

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
        gw_rpc_current = NULL;
#endif
        atomic_store_explicit(&c->guest_done, 1, memory_order_release);
        fb_event_notify(&G->host_control);
        return result; /* guest_done permits immediate slot reuse. */
      }
      fb_event_wait(&c->guest_event, observed);
    }

    gid = i;
    gdepth = 0;
    *env = &fg_env;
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
  gw_rpc_current = NULL;
#endif
  atomic_store_explicit(&c->guest_done, 1, memory_order_release);
  fb_event_notify(&G->host_control);
  gid = -1;
  return JNI_OK;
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

void full_guest_start(struct shared *s) {
  G = (struct full_bridge *)s->full_bridge;
  struct fb_call *hello = &fb_context_at(G, 0)->call[0];
  if (!fb_loader_acknowledge(hello)) {
    dprintf(2, "LOADER_PROTOCOL_MISMATCH matching Host/layout required\n");
    atomic_store_explicit(&s->phase, -1, memory_order_release);
    syscall(SYS_exit, 95);
    __builtin_unreachable();
  }
  guest_jni_version = hello->args[11].i;
  if (hello->args[10].j != FB_JNI_HELLO ||
      !gw_jni_accepts(GW_JNI_MAX_VERSION, guest_jni_version)) {
    dprintf(2, "JNI_CAPABILITIES_MISMATCH Host capability required\n");
    atomic_store_explicit(&s->phase, -1, memory_order_release);
    syscall(SYS_exit, 95);
    __builtin_unreachable();
  }
  hello->args[12].j = FB_JNI_ACK;

#if GW_FUTEX_WAKE_FILTER
  if (fb_context_at(G, 0)->call[0].args[7].j != FB_WAKE_FILTER_HELLO) {
    dprintf(
        2,
        "WAKE_FILTER_MISMATCH Guest requires matching Host event encoding\n");
    atomic_store_explicit(&s->phase, -1, memory_order_release);
    syscall(SYS_exit, 94);
    __builtin_unreachable();
  }
  fb_context_at(G, 0)->call[0].args[8].j = FB_WAKE_FILTER_ACK;
#endif
#if GW_RPC_PROFILE
  metrics_connect(s);
#endif

  gid = 0;
  gdepth = 0;
  fb_context_at(G, 0)->guest_tid = (int)syscall(SYS_gettid);
}

void full_guest_poll(void) {
  fg_pump();
}
