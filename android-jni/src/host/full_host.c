#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "host_internal.h"
#include "array_copy_policy.h"
#include "dlopen_backend.h"
#include "jni_vm_adapter.h"
#include "direct_handoff.h"
#include "image_policy.h"
#include "host_bridge.h"
#include "host_lifecycle.h"
#include "bootstrap_wire.h"
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal.h"
#endif

struct full_bridge *gw_host_bridge;
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
gw_jni_peer_router_v1 gw_active_peer_router __attribute__((visibility("hidden")));
#endif
JavaVM *gw_host_vm;
#if GW_BAMBOO_CARRIER
JNIEnv gw_vm_functions;
#endif
jint gw_host_jni_version;
__thread struct host_context *gw_host_current;
static pthread_t lifecycle_owner;
static pthread_mutex_t lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;

_Static_assert(GW_HOST_NEW == 0 && GW_HOST_STARTING == 1 &&
                   GW_HOST_STARTED == 2 && GW_HOST_READY == 3 &&
                   GW_HOST_STOPPING == 4 && GW_HOST_STOPPED == 5 &&
                   GW_HOST_QUARANTINED == 6 && FB_FREE == 0 &&
                   FB_RUNNING == 2 && FB_GUEST_ATTACH == 6 &&
                   FB_ATTACH_STARTING == 7 && FB_ATTACH_FAILED == 9 &&
                   JNI_OK == 0 && JNI_ERR == -1 &&
                   sizeof(_Atomic(uintptr_t)) == sizeof(uintptr_t) &&
                   _Alignof(_Atomic(uintptr_t)) == _Alignof(uintptr_t) &&
                   sizeof(_Atomic int) == sizeof(int) &&
                   _Alignof(_Atomic int) == _Alignof(int),
               "Host lifecycle Zig ABI");

static void lock_lifecycle(void) {
  if (pthread_mutex_lock(&lifecycle_mutex)) {
    abort();
  }
}

static void unlock_lifecycle(void) {
  if (pthread_mutex_unlock(&lifecycle_mutex)) {
    abort();
  }
}

static const struct gw_host_claim_ops claim_ops = {
    lock_lifecycle, unlock_lifecycle, gw_dlopen_is_quarantined};

enum gw_host_state full_host_state(void) {
  return gw_host_lifecycle_phase(gw_dlopen_is_quarantined());
}

static int lifecycle_on_owner(int expected) {
  return full_host_state() == (enum gw_host_state)expected &&
         pthread_equal(pthread_self(), lifecycle_owner) && gw_host_current &&
         gw_host_current->id == 0;
}

struct host_slot {
  struct host_context context;
  pthread_t helper;
  int helper_live;
#if GW_RPC_PROFILE
  struct gw_rpc_row metrics;
#endif
};

static void *allocate_host_slot(void) {
  return calloc(1, sizeof(struct host_slot));
}

static struct host_slot *host_slot(int id, int create) {
  struct fb_context *w = fb_context_at(gw_host_bridge, id);
  if (!w) {
    return NULL;
  }

  struct host_slot *slot = gw_host_slot_lookup(
      &w->host_private, create ? allocate_host_slot : NULL, free);
#if GW_RPC_PROFILE
  if (slot) {
    atomic_store_explicit(&w->host_metrics, (uintptr_t)&slot->metrics,
                          memory_order_release);
  }
#endif
  return slot;
}

static pthread_t controller;
static pthread_key_t context_key;
/* Only application context retirement takes a read lock. Shutdown must
 * exclude new releases from the idle check through pthread_key_delete.
 * No lock on native entry, lookup, or the loader's own temporary context. */
static pthread_rwlock_t context_lifetime = PTHREAD_RWLOCK_INITIALIZER;

jclass gw_host_helper_class;
jmethodID gw_host_describe_method, gw_host_declaring_method;
static struct gw_image_policy image_policy;
#ifndef __ANDROID__
static int use_vm_adapter;
static const struct gw_jni_vm_adapter_v1 *vm_adapter;

/* Registration is pre-start only: once the bridge exists the adapter is
   frozen, and a different adapter may never replace a registered one. */
int gw_jni_register_vm_adapter(const struct gw_jni_vm_adapter_v1 *adapter) {
  if (!adapter || adapter->abi_version != GW_JNI_VM_ADAPTER_V1 ||
      adapter->struct_size < sizeof *adapter || !adapter->install ||
      !adapter->restore) {
    return GW_ERROR;
  }

  return gw_host_lifecycle_register_adapter(adapter, &claim_ops) ? GW_OK
                                                                 : GW_ERROR;
}
#endif
#if GW_RPC_PROFILE
_Thread_local struct gw_rpc_row *gw_rpc_current
    __attribute__((visibility("hidden")));
_Thread_local struct gw_rpc_scope *gw_rpc_scope_current
    __attribute__((visibility("hidden")));
/* The extra Host row belongs solely to its controller, not context zero. */
static struct gw_rpc_row controller_metrics;
static _Atomic(uintptr_t) guest_metrics;
static struct gw_rpc_stage_cost host_clock_floor;
static const struct gw_rpc_stage_cost *guest_clock_floor;

static struct gw_rpc_row *metric_row(int guest, unsigned context) {
  struct fb_context *w = fb_context_at(gw_host_bridge, (int)context);
  if (!w) {
    return NULL;
  }

  return (void *)atomic_load_explicit(
      guest ? &w->guest_metrics : &w->host_metrics, memory_order_acquire);
}

struct gw_handoff_row *gw_rpc_peer_handoff(unsigned context) {
  struct gw_rpc_row *row = metric_row(1, context);
  return row ? &row->handoff : NULL;
}

int gw_rpc_handoff_snapshot(struct gw_handoff_snapshot *out, size_t size) {
  if (!out || size < sizeof *out) {
    errno = EINVAL;
    return -1;
  }

  const struct gw_rpc_row *guest =
      (const void *)atomic_load_explicit(&guest_metrics, memory_order_acquire);
  if (!guest) {
    errno = ENODEV;
    return -1;
  }

  int saved = errno;
  memset(out, 0, sizeof *out);
  out->abi_version = GW_HANDOFF_ABI;
  out->struct_size = sizeof *out;
  out->contexts = fb_context_capacity(gw_host_bridge);
  out->sample_shift = GW_HANDOFF_SAMPLE_SHIFT;
  out->monotonic_ns = gw_handoff_clock(CLOCK_MONOTONIC);

  gw_handoff_accumulate(&out->host, &controller_metrics.handoff);
  for (int i = 0; i < fb_context_capacity(gw_host_bridge); i++) {
    struct gw_rpc_row *h = metric_row(0, (unsigned)i),
                      *g = metric_row(1, (unsigned)i);
    if (h) {
      gw_handoff_accumulate(&out->host, &h->handoff);
    }
    if (g) {
      gw_handoff_accumulate(&out->guest, &g->handoff);
    }
  }

  errno = saved;
  return 0;
}

int gw_rpc_diagnostics_snapshot(struct gw_rpc_snapshot *out, size_t size) {
  if (!out || size < sizeof *out) {
    errno = EINVAL;
    return -1;
  }

  const struct gw_rpc_row *guest =
      (const void *)atomic_load_explicit(&guest_metrics, memory_order_acquire);
  if (!guest) {
    errno = ENODEV;
    return -1;
  }

  int saved = errno;
  memset(out, 0, sizeof *out);
  out->abi_version = GW_RPC_METRICS_ABI;
  out->struct_size = sizeof *out;
  out->enabled = 1;
  out->contexts = fb_context_capacity(gw_host_bridge);
  out->spin_budget_ns = GW_RPC_SPIN_NS;
  out->monotonic_ns = gw_rpc_clock(NULL);

  gw_rpc_accumulate(&out->host, &controller_metrics);
  for (int i = 0; i < fb_context_capacity(gw_host_bridge); i++) {
    struct gw_rpc_row *h = metric_row(0, (unsigned)i),
                      *g = metric_row(1, (unsigned)i);
    if (h) {
      gw_rpc_accumulate(&out->host, h);
    }
    if (g) {
      gw_rpc_accumulate(&out->guest, g);
    }
  }

  errno = saved;
  return 0;
}

int gw_rpc_breakdown_snapshot(struct gw_rpc_breakdown *out, size_t size) {
  if (!out || size < sizeof *out) {
    errno = EINVAL;
    return -1;
  }

  const struct gw_rpc_row *guest =
      (const void *)atomic_load_explicit(&guest_metrics, memory_order_acquire);
  if (!guest) {
    errno = ENODEV;
    return -1;
  }

  int saved = errno;
  memset(out, 0, sizeof *out);
  out->abi_version = GW_RPC_BREAKDOWN_ABI;
  out->struct_size = sizeof *out;
  out->enabled = 1;
  out->contexts = fb_context_capacity(gw_host_bridge);
  out->sample_shift = GW_RPC_SAMPLE_SHIFT;
  out->stage_count = GW_RPC_STAGE_COUNT;
  out->api_slots = GW_RPC_API_SLOTS;
  out->monotonic_ns = gw_rpc_clock(NULL);
  out->spin_budget_ns = GW_RPC_SPIN_NS;
  out->host_clock_floor = host_clock_floor;
  out->guest_clock_floor = *guest_clock_floor;

  for (int domain = 0; domain < 2; domain++) {
    struct gw_rpc_stage_cost *stages = domain ? out->guest : out->host;
    int count = fb_context_capacity(gw_host_bridge);
    for (int i = 0; i < count + !domain; i++) {
      const struct gw_rpc_row *row =
          i == count ? &controller_metrics : metric_row(domain, (unsigned)i);
      if (!row) {
        continue;
      }
      for (unsigned stage = 0; stage < GW_RPC_STAGE_COUNT; stage++) {
        gw_rpc_cost_accumulate(&stages[stage], &row->stage[stage]);
      }
      for (unsigned outcome = 0; outcome < GW_RPC_NOTIFY_OUTCOME_COUNT;
           outcome++) {
        gw_rpc_cost_accumulate(
            domain ? &out->guest_notify[outcome] : &out->host_notify[outcome],
            &row->notify[outcome]);
      }
      if (!domain) {
        for (unsigned api = 0; api < GW_RPC_API_SLOTS; api++) {
          const struct gw_rpc_api_row *in = &row->api[api];
          struct gw_rpc_api_cost *cost = &out->api[api];
#define GW_RPC_API_SUM(name) \
  cost->name += atomic_load_explicit(&in->name, memory_order_relaxed)
          GW_RPC_API_SUM(served_calls);
          GW_RPC_API_SUM(executed_calls);
          GW_RPC_API_SUM(samples);
          GW_RPC_API_SUM(wall_ns);
          GW_RPC_API_SUM(cpu_ns);
          GW_RPC_API_SUM(clock_errors);
#undef GW_RPC_API_SUM
        }
      }
    }
  }

  for (unsigned api = 0; api < GW_RPC_API_SLOTS; api++) {
    out->api[api].existing_hits = fb_total_hits(gw_host_bridge, api);
  }

  errno = saved;
  return 0;
}

static void metrics_prepare(struct host_slot *owner, struct fb_context *wire) {
  gw_rpc_calibrate(&host_clock_floor);
  gw_rpc_current = &owner->metrics;

  struct fb_call *hello = &wire->call[0];
  hello->op = FB_RPC_PROFILE_HELLO;
  hello->args[0].j = GW_RPC_METRICS_ABI;
  hello->args[1].j = sizeof *gw_host_bridge;
  hello->args[2].j = FB_CONTEXTS;
  hello->args[3].j = GW_RPC_SPIN_NS;
  hello->args[4].j = sizeof(struct gw_rpc_row);
  hello->args[5].j = GW_RPC_BREAKDOWN_ABI;
  hello->args[9].j = (jlong)(uintptr_t)gw_rpc_current;
}

static int metrics_accept(void) {
  if (atomic_load_explicit(&guest_metrics, memory_order_acquire)) {
    return 1;
  }
  if (!gw_host_bridge) {
    fprintf(stderr,
            "RPC_PROFILE_MISMATCH Host has not initialized the bridge\n");
    return 0;
  }

  struct fb_call *hello = &fb_context_at(gw_host_bridge, 0)->call[0];
  if (hello->op != FB_RPC_PROFILE_HELLO || hello->error != FB_RPC_PROFILE_ACK ||
      !hello->result.j || !hello->args[6].j) {
    fprintf(stderr,
            "RPC_PROFILE_MISMATCH Host requires matching diagnostic Guest\n");
    return 0;
  }

  guest_clock_floor = (const void *)(uintptr_t)hello->args[6].j;
  atomic_store_explicit(&guest_metrics, (uintptr_t)hello->result.j,
                        memory_order_release);
  hello->op = hello->error = 0;
  hello->result = (jvalue){0};
  return 1;
}
#endif
static uint64_t transport_current_module(JNIEnv *env) {
  (void)env;
  return gw_host_current ? gw_host_current->module : 0;
}

/* Release the calling carrier's adopted domain before recycling its slot.
   Context zero and Guest-initiated attachments have separate lifetimes. */
static int context_finish(struct host_context *c, int thread_exiting) {
  if (gw_dlopen_is_quarantined()) {
    return EIO; /* Context/resources stay pinned. */
  }
  if (!gw_host_bridge || !atomic_load(&gw_host_bridge->running) || !c ||
      c->id == 0) {
    return 0;
  }

  struct fb_context *w = fb_context_at(gw_host_bridge, c->id);
  if (w->origin) {
    return 0;
  }

  atomic_store(&w->closing, 1);
  int error = gw_domain_context_stop(c, thread_exiting);
  if (error) {
    atomic_store(&w->closing, 0);
    return error;
  }

  fh_drop_locals(c, 0);
  /* A successful release must not leave a destructor pointing at a slot
   * which another carrier can already reuse. pthread exit clears it for us. */
  if (!thread_exiting && pthread_setspecific(context_key, NULL)) {
    gw_dlopen_quarantine();
    return EIO;
  }
#if GW_RPC_PROFILE
  gw_rpc_current = NULL;
#endif
  atomic_store_explicit(&w->state, FB_FREE, memory_order_release);
  gw_host_current = NULL;
  return 0;
}

static void context_destructor(void *ptr) {
  if (pthread_rwlock_rdlock(&context_lifetime)) {
    gw_dlopen_quarantine();
    return;
  }
  int error = context_finish(ptr, 1);
  pthread_rwlock_unlock(&context_lifetime);
#ifdef GW_DOMAIN_NONLOCAL
  if (!error) {
    error = gw_nonlocal_finish_thread();
  }
#endif
  if (error) {
    gw_dlopen_quarantine();
  }
}

static int release_context(void) {
  struct host_context *c = gw_host_current;
  if (!c || !c->id || !atomic_load(&gw_host_bridge->running) ||
      atomic_load(&fb_context_at(gw_host_bridge, c->id)->origin)) {
    return 0;
  }
  if (c->depth || c->module || c->local_depth || c->emergency || c->critical ||
      atomic_load(&fb_context_at(gw_host_bridge, c->id)->closing)) {
    return EBUSY;
  }
  return context_finish(c, 0);
}

#ifdef GW_DOMAIN_JNI
/* The loader's temporary carrier is already protected by its close
 * transaction. Other explicit releases go through the admission check. */
int gw_domain_release_context(void) {
  return release_context();
}
#endif

int fh_release_application_context(JNIEnv *env) {
  struct host_context *c = gw_host_current;
  /* Never wait for shutdown on a VM helper that shutdown may be joining.
   * Slot storage and the bridge mapping remain pinned for the process. */
  if (!c || !c->id ||
      atomic_load(&fb_context_at(gw_host_bridge, c->id)->origin)) {
    return 0;
  }
  if (env && c->env != env) {
    return EINVAL;
  }
  if (pthread_rwlock_tryrdlock(&context_lifetime)) {
    return EBUSY;
  }
  int error = release_context();
  pthread_rwlock_unlock(&context_lifetime);
  return error;
}

/* Bind the calling JNIEnv to a bridge context, reserving one on first use.
   The CAS claims the slot; per-use fields are reset but the event epochs
   are preserved (see fb_context). Adoption completes on the calling thread.
   Failure preserves any pending exception, otherwise raises a typed Java
   error; loader callers also receive a structured status. */
static struct host_context *context_failure(JNIEnv *env,
                                            struct gw_loader_error *error,
                                            int code, const char *message) {
  gw_loader_fail(error, code, message);
  fh_throw(env, code == GW_E_CAPACITY ? FB_FAILURE_MEMORY : FB_FAILURE_STATE,
           message);
  if (gw_host_bridge) {
    atomic_fetch_add(&gw_host_bridge->errors, 1);
  }
  return NULL;
}

struct host_context *fh_context(JNIEnv *env, struct gw_loader_error *error) {
  if (gw_dlopen_is_quarantined()) {
    return context_failure(env, error, GW_E_QUARANTINED,
                           "Guest bridge quarantined; discard process");
  }
  if (!gw_host_bridge || !atomic_load(&gw_host_bridge->running)) {
    return context_failure(env, error, GW_E_NOT_READY,
                           "JNI bridge is not running");
  }
  if (gw_host_current) {
    gw_host_current->env = env;
    return gw_host_current;
  }

  struct fb_context *w;
  int i = fb_reserve_context(gw_host_bridge, &w);
  if (i >= 0) {
    struct host_slot *slot = host_slot(i, 1);
    if (!slot) {
      atomic_store_explicit(&w->state, FB_FREE, memory_order_release);
      return context_failure(env, error, GW_E_CAPACITY,
                             "Cannot allocate Host context");
    }

    fb_context_reset(w);
    w->host_tid = (int)syscall(SYS_gettid);
    w->origin = 0;

    struct host_context *c = &slot->context;
    memset(c, 0, sizeof *c);
    c->id = i;
    c->env = env;
    gw_host_current = c;
#if GW_RPC_PROFILE
    gw_rpc_current = &slot->metrics;
#endif
    if (pthread_setspecific(context_key, c)) {
      gw_host_current = NULL;
#if GW_RPC_PROFILE
      gw_rpc_current = NULL;
#endif
      atomic_store_explicit(&w->state, FB_FREE, memory_order_release);
      return context_failure(env, error, GW_E_CAPACITY,
                             "Cannot allocate Host thread-local context");
    }

    struct gw_adoption_failure failure = {"unknown", 0};
    int status = gw_domain_context_start(c, &failure);
    if (status != JNI_OK) {
      char detail[192];
      snprintf(detail, sizeof detail,
               "Cannot adopt Guest domain for Host thread "
               "(stage=%s rc=%d status=%d tid=%d slot=%d capacity=%d)",
               failure.stage, failure.code, status, w->host_tid, i,
               fb_context_capacity(gw_host_bridge));
      fprintf(stderr, "GUEST_ADOPT %s\n", detail);
      pthread_setspecific(context_key, NULL);
      gw_host_current = NULL;
#if GW_RPC_PROFILE
      gw_rpc_current = NULL;
#endif
      atomic_store_explicit(&w->state, FB_FREE, memory_order_release);
      if (gw_dlopen_is_quarantined()) {
        return context_failure(env, error, GW_E_QUARANTINED,
                               "Guest bridge quarantined; discard process");
      }
      if (status == GW_DOMAIN_CONTEXT_BUSY) {
        return context_failure(env, error, GW_E_BUSY,
                               "Guest loader transaction is active");
      }
      return context_failure(env, error,
                             status == JNI_ENOMEM ? GW_E_CAPACITY : GW_E_BRIDGE,
                             detail);
    }
    atomic_store_explicit(&w->state, FB_RUNNING, memory_order_release);
    return c;
  }

  return context_failure(env, error, GW_E_CAPACITY,
                         "JNI bridge context capacity exhausted");
}

/* Thread body for a Guest-requested context: attach to the VM (as daemon
   when asked), service inbound JNI rpc until closing or shutdown, then
   detach. PushLocalFrame bounds every local created while attached;
   PopLocalFrame(NULL) discards them all before DetachCurrentThread. */
static void *attached_helper(void *opaque) {
  int i = (int)(intptr_t)opaque;
  struct fb_context *w = fb_context_at(gw_host_bridge, i);
  struct host_slot *slot = host_slot(i, 0);
  struct host_context *c = &slot->context;
  memset(c, 0, sizeof *c);
  c->id = i;
  gw_host_current = c;
#if GW_RPC_PROFILE
  gw_rpc_current = &slot->metrics;
#endif

  JNIEnv *env = NULL;
  JavaVMAttachArgs args = {.version = JNI_VERSION_1_6};
#if GW_BAMBOO_CARRIER
  args.name = w->peer.name;
  args.group = w->peer.group;
#else
  args.name = w->name[0] ? w->name : NULL;
#endif
  jint rc =
      w->daemon
          ? (*gw_host_vm)->AttachCurrentThreadAsDaemon(gw_host_vm, &env, &args)
          : (*gw_host_vm)->AttachCurrentThread(gw_host_vm, &env, &args);

  if (rc != JNI_OK) {
    w->attach_result = rc;
    atomic_store(&w->state, FB_ATTACH_FAILED);
    atomic_store_explicit(&w->host_done, 1, memory_order_release);
    fb_event_notify(&w->guest_event);
    gw_host_current = NULL;
#if GW_RPC_PROFILE
    gw_rpc_current = NULL;
#endif
    return NULL;
  }

  c->env = env;
  w->host_tid = (int)syscall(SYS_gettid);
  rc = (*env)->PushLocalFrame(env, 1024);
#if GW_BAMBOO_CARRIER
  if (rc == JNI_OK) {
    if (gw_active_peer_router(env, w->peer.low, w->peer.high,
                              w->peer.entries,
                              gw_jni_routed_slots(gw_host_jni_version),
                              w->peer.tp)) {
      (*env)->PopLocalFrame(env, NULL);
      rc = JNI_ERR;
    } else {
      w->peer.public_env = env;
    }
  }
#endif
  if (rc != JNI_OK) {
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);
    }
    (*gw_host_vm)->DetachCurrentThread(gw_host_vm);
    w->attach_result = rc;
    atomic_store_explicit(&w->state, FB_ATTACH_FAILED, memory_order_release);
    atomic_store_explicit(&w->host_done, 1, memory_order_release);
    fb_event_notify(&w->guest_event);
    gw_host_current = NULL;
#if GW_RPC_PROFILE
    gw_rpc_current = NULL;
#endif
    return NULL;
  }
  c->local_depth = 1;
  atomic_store_explicit(&w->state, FB_RUNNING, memory_order_release);
  fb_event_notify(&w->guest_event);

  for (;;) {
    uint32_t observed = fb_event_sample(&w->host_event);
    full_host_poll();
    if (!atomic_load(&gw_host_bridge->running) || atomic_load(&w->closing)) {
      break;
    }
    fb_event_wait(&w->host_event, observed);
  }

#if GW_BAMBOO_CARRIER
  if (gw_active_peer_router(env, 0, 0, NULL, 0, 0)) {
    gw_dlopen_quarantine();
    rc = JNI_ERR;
  }
#endif
  (*env)->PopLocalFrame(env, NULL);
  fh_drop_locals(c, 0);
  jint detached = (*gw_host_vm)->DetachCurrentThread(gw_host_vm);
  w->attach_result = rc == JNI_OK ? detached : rc;
  atomic_store_explicit(&w->host_done, 1, memory_order_release);
  fb_event_notify(&w->guest_event);
  fb_event_notify(&gw_host_bridge->host_control);

  gw_host_current = NULL;
#if GW_RPC_PROFILE
  gw_rpc_current = NULL;
#endif
  return NULL;
}

/* Owns helper creation/reaping even while every JRE caller is asleep in Java.
   This bionic thread never invokes JNI; attached helpers own their own JNIEnv.
 */
static void *host_controller(void *unused) {
  (void)unused;
#if GW_RPC_PROFILE
  gw_rpc_current = &controller_metrics;
#endif

  for (;;) {
    uint32_t observed = fb_event_sample(&gw_host_bridge->host_control);
    if (!atomic_load(&gw_host_bridge->running)) {
      break;
    }
    for (int i = 1; i < fb_context_capacity(gw_host_bridge); i++) {
      struct fb_context *w = fb_context_at(gw_host_bridge, i);
      enum gw_host_slot_action action = gw_host_slot_action_for(
          &w->state, &w->origin, &w->host_done, &w->guest_done);
      if (action == GW_HOST_SLOT_ATTACH) {
        struct host_slot *slot = host_slot(i, 1);
        if (slot) {
          slot->helper_live = 1;
        }
        if (!slot || pthread_create(&slot->helper, NULL, attached_helper,
                                    (void *)(intptr_t)i)) {
          if (slot) {
            slot->helper_live = 0;
          }
          w->attach_result = JNI_ENOMEM;
          atomic_store(&w->state, FB_ATTACH_FAILED);
          atomic_store_explicit(&w->host_done, 1, memory_order_release);
          atomic_fetch_add(&gw_host_bridge->errors, 1);
          fb_event_notify(&w->guest_event);
        }
      } else if (action == GW_HOST_SLOT_REAP) {
        struct host_slot *slot = host_slot(i, 0);
        if (slot && slot->helper_live) {
          pthread_join(slot->helper, NULL);
          slot->helper_live = 0;
        }
        atomic_store_explicit(&w->state, FB_FREE, memory_order_release);
      }
    }
    if (atomic_load(&gw_host_bridge->running)) {
      fb_event_wait(&gw_host_bridge->host_control, observed);
    }
  }

  return NULL;
}

/* Drain pending Guest->Host JNI requests on the current context's rpc
   slots. Invoked while blocked in fh_command and from helper wait loops;
   without it a Host thread waiting on the Guest could not answer callbacks
   arriving on its own context. */
void full_host_poll(void) {
  if (!gw_host_bridge) {
    return;
  }

  if (gw_host_current) {
    struct fb_context *w = fb_context_at(gw_host_bridge, gw_host_current->id);
    struct fb_rpc *emergency = &w->emergency;
    if (atomic_load_explicit(&emergency->request, memory_order_acquire) !=
            atomic_load(&emergency->response) &&
        !atomic_load(&emergency->active)) {
      fh_service(gw_host_current, emergency);
    }
    int top = atomic_load_explicit(&w->rpc_top, memory_order_acquire);
    struct fb_rpc *r = fb_rpc_at(w, top);
    if (r &&
        atomic_load_explicit(&r->request, memory_order_acquire) !=
            atomic_load(&r->response) &&
        !atomic_load(&r->active)) {
      fh_service(gw_host_current, r);
    }
  }
}

/* One-time bridge bring-up from the launcher thread: validate the config,
   allocate the zeroed shared bridge (refuses re-init in-process), pin
   BridgeTypes, configure the loader transports and image policy, install
   the legacy adapter when requested, and start the controller. The Guest
   handshake must still pass full_host_ready before any load is allowed. */
static int start_bridge(struct full_bridge **bridge, JNIEnv *env,
                        const struct gw_host_bridge_config *options) {
  const char *dir = options->native_directory;
#ifndef __ANDROID__
  use_vm_adapter = (options->flags & GW_HOST_VM_ADAPTER) != 0;
#endif
  struct fh_array_policy arrays = fh_array_copy_policy(env, options->flags);
#if GW_BAMBOO_CARRIER
  if (arrays.small_bytes && fh_enable_vm_array_cache()) {
    /* Helpers and teardown paths must send the same pointers to the VM. */
    arrays = (struct fh_array_policy){0, 0};
    printf("ARRAY_COPY_OWNER vm=1\n");
  }
#endif
  fh_array_copy_start(arrays.cache, arrays.small_bytes);
  printf("BINDING_REGISTRY backend=%s\n", fh_binding_backend());

  gw_host_bridge = mmap(NULL, sizeof *gw_host_bridge, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (gw_host_bridge == MAP_FAILED) {
    gw_host_bridge = NULL;
    fh_throw(env, FB_FAILURE_MEMORY, "Cannot map JNI bridge shared state");
    return JNI_ERR;
  }
  *bridge = gw_host_bridge;
  jint host_version = (*env)->GetVersion(env);
#if GW_BAMBOO_CARRIER
  if (!gw_jni_routed_slots(host_version)) return JNI_ERR;
  /* BambooJDK initializes on its own daemon before publishing the bridge.
     Share only the VM function table, never the daemon's JNIEnv pointer.
     A later application thread may own an LWJGL copy with reserved slots. */
  gw_vm_functions = *env;
  gw_host_jni_version = host_version;
#else
  gw_host_jni_version = gw_jni_negotiate(host_version);
#endif
  if (gw_host_jni_version < JNI_VERSION_1_6) {
    return JNI_ERR;
  }

  if ((*env)->GetJavaVM(env, &gw_host_vm) != JNI_OK) {
    return JNI_ERR;
  }
  if (pthread_key_create(&context_key, context_destructor)) {
    fh_throw(env, FB_FAILURE_MEMORY, "Cannot allocate JNI context TLS key");
    return JNI_ERR;
  }

  struct host_slot *owner = host_slot(0, 1);
  struct fb_context *owner_wire = fb_context_at(gw_host_bridge, 0);
  if (!owner || !owner_wire) {
    fh_throw(env, FB_FAILURE_MEMORY, "Cannot allocate initial JNI context");
    return JNI_ERR;
  }
  fb_context_reset(owner_wire);
#if GW_RPC_PROFILE
  metrics_prepare(owner, owner_wire);
#endif
  owner->context = (struct host_context){.env = env, .id = 0};
  gw_host_current = &owner->context;
  if (pthread_setspecific(context_key, gw_host_current)) {
    gw_host_current = NULL;
    fh_throw(env, FB_FAILURE_MEMORY, "Cannot bind initial JNI context");
    return JNI_ERR;
  }
  owner_wire->host_tid = (int)syscall(SYS_gettid);
  atomic_store(&owner_wire->state, FB_RUNNING);
  atomic_store(&gw_host_bridge->running, 1);

  jclass cls = (*env)->FindClass(env, "dev/glibc/worker/BridgeTypes");
  if (!cls) {
    return JNI_ERR;
  }
  gw_host_helper_class = (jclass)(*env)->NewGlobalRef(env, cls);
  (*env)->DeleteLocalRef(env, cls);
  if (!gw_host_helper_class) {
    return JNI_ERR;
  }

  gw_host_describe_method =
      (*env)->GetStaticMethodID(env, gw_host_helper_class, "describeMember",
                                "(Ljava/lang/Object;)Ljava/lang/String;");
  if (!gw_host_describe_method) {
    return JNI_ERR;
  }

  gw_host_declaring_method =
      (*env)->GetStaticMethodID(env, gw_host_helper_class, "declaringClass",
                                "(Ljava/lang/Object;)Ljava/lang/Class;");
  if (!gw_host_declaring_method) {
    return JNI_ERR;
  }

  struct gw_loader_error error = {0};
  if (gw_image_policy_start(&image_policy, env, dir, options->image_catalog,
                            (options->flags & GW_HOST_DIRECT_IMAGES) != 0,
                            &error) != GW_OK) {
    goto fail;
  }

  struct gw_loader_config config = {
      .transport = {.load = fh_transport_load,
                    .close = fh_transport_close,
                    .find = fh_transport_find,
                    .current_module = transport_current_module},
      .resolve_image = gw_image_policy_resolve,
      .image_context = &image_policy,
      .counters = gw_host_bridge};
  if (gw_loader_configure(&config, &error) != GW_OK) {
    goto fail;
  }

#ifndef __ANDROID__
  const char *jre_path = options->abi_version == GW_HOST_BRIDGE_CONFIG_V2
                             ? options->jre_library_path
                             : NULL;
  if (use_vm_adapter &&
      vm_adapter->install(env, dir, jre_path, &error) != GW_OK) {
    goto fail;
  }

#endif
  if (pthread_create(&controller, NULL, host_controller, NULL)) {
    gw_loader_fail(&error, GW_E_BRIDGE, "Cannot create Host controller");
    goto fail;
  }

  return JNI_OK;
fail:
  printf("LOADER_BACKEND initialization_failed code=%d message=%s\n",
         error.code, error.message);
  return JNI_ERR;
}

/* Claim the process once, before publishing any bridge state. Validation and
   missing-adapter errors leave NEW; failures after the claim retain resources
   and require process disposal rather than a partially initialized shutdown. */
int full_host_start(struct full_bridge **bridge, JNIEnv *env,
                    const struct gw_host_bridge_config *options) {
  if (!bridge || !env || !options ||
      (options->abi_version != GW_HOST_BRIDGE_CONFIG_V1 &&
       options->abi_version != GW_HOST_BRIDGE_CONFIG_V2) ||
      options->struct_size < GW_HOST_BRIDGE_CONFIG_V1_SIZE ||
      (options->abi_version == GW_HOST_BRIDGE_CONFIG_V2 &&
       options->struct_size < sizeof *options) ||
      (options->flags &
       ~(GW_HOST_VM_ADAPTER | GW_HOST_DIRECT_IMAGES | GW_HOST_ARRAY_COPY_CACHE |
         GW_HOST_DISABLE_ARRAY_COPY_CACHE | GW_HOST_VM_ENV |
         GW_HOST_VM_HANDLES)) ||
      !options->native_directory || !options->image_catalog) {
    return JNI_ERR;
  }

#if GW_BAMBOO_CARRIER
  const uint32_t required = GW_HOST_VM_ENV | GW_HOST_VM_HANDLES;
  if ((options->flags & required) != required) return JNI_ERR;
#else
  if (options->flags & (GW_HOST_VM_ENV | GW_HOST_VM_HANDLES)) return JNI_ERR;
#endif
#ifdef __ANDROID__
  if (options->flags & GW_HOST_VM_ADAPTER) return JNI_ERR;
  const struct gw_jni_vm_adapter_v1 *unused = NULL;
  enum gw_host_start_claim claim = gw_host_lifecycle_claim(0, &unused, &claim_ops);
#else
  enum gw_host_start_claim claim = gw_host_lifecycle_claim(
      (options->flags & GW_HOST_VM_ADAPTER) != 0, &vm_adapter, &claim_ops);
  if (claim == GW_HOST_ADAPTER_MISSING) {
    fprintf(stderr, "JNI adapter requested but jvm-jni is not registered\n");
    return JNI_ERR;
  }
#endif
  if (claim != GW_HOST_CLAIMED) {
    return JNI_ERR;
  }
  lifecycle_owner = pthread_self();
  int result = start_bridge(bridge, env, options);
  if (result != JNI_OK) {
    gw_dlopen_quarantine();
  } else {
    gw_host_lifecycle_complete(GW_HOST_COMPLETE_START);
  }
  return result;
}

/* The fixed startup result gates every access to Guest-owned state. */
static int accept_guest(const struct gw_jni_bootstrap *boot) {
  if (!boot || gw_jni_boot_status(boot) ||
      boot->jni_version != (uint32_t)gw_host_jni_version) {
    fprintf(stderr, "JNI_BOOTSTRAP_MISMATCH matching Guest required\n");
    return JNI_ERR;
  }
  printf("LOADER_PROTOCOL version=%u matched=1\n", boot->version);
#if GW_RPC_PROFILE
  if (!metrics_accept()) {
    return JNI_ERR;
  }
#endif

  struct gw_loader_error error = {0};
  int rc = gw_loader_activate(&error);
  if (rc != GW_OK) {
    printf("LOADER_BACKEND activation_failed=%s\n", error.message);
  }
  return rc == GW_OK ? JNI_OK : JNI_ERR;
}

int full_host_ready(const struct gw_jni_bootstrap *boot) {
  if (!lifecycle_on_owner(GW_HOST_STARTED)) {
    return JNI_ERR;
  }

  int result = accept_guest(boot);

  if (result == JNI_OK) {
    gw_host_lifecycle_complete(GW_HOST_COMPLETE_READY);
  } else {
    gw_dlopen_quarantine();
  }
  return result;
}

static int shutdown_requests_idle(struct fb_context *w) {
  if (atomic_load(&w->emergency.active) ||
      atomic_load(&w->emergency.request) !=
          atomic_load(&w->emergency.response)) {
    return 0;
  }

  for (int depth = 0; depth < fb_frame_capacity(w); depth++) {
    struct fb_call *call = fb_call_at(w, depth);
    struct fb_rpc *rpc = fb_rpc_at(w, depth);
    if (atomic_load(&call->request) != atomic_load(&call->response) ||
        atomic_load(&rpc->active) ||
        atomic_load(&rpc->request) != atomic_load(&rpc->response)) {
      return 0;
    }
  }

  return 1;
}

/* Idle Host bindings may outlive the bridge (e.g. VM reference-handler
   threads); their TLS/private mappings remain pinned. Guest attachments must
   detach and be reaped. Thread exit alone is insufficient: the Host destructor
   may still be releasing references. The owner must already have stopped
   producers; this snapshot is not a concurrent admission gate. */
static int shutdown_contexts_idle(void) {
  if (gw_host_current->depth || gw_host_current->module ||
      gw_host_current->emergency) {
    fprintf(stderr, "JNI shutdown refused: owner still executing\n");
    return 0;
  }

  for (int i = 0; i < fb_context_capacity(gw_host_bridge); i++) {
    struct fb_context *w = fb_context_at(gw_host_bridge, i);
    if (!gw_host_slot_idle(&w->state, &w->origin, &w->closing) ||
        !shutdown_requests_idle(w)) {
      fprintf(stderr,
              "JNI shutdown refused: context=%d state=%d origin=%d "
              "host_done=%d guest_done=%d\n",
              i, atomic_load(&w->state), atomic_load(&w->origin),
              atomic_load(&w->host_done), atomic_load(&w->guest_done));
      return 0;
    }
  }

  return 1;
}

int fh_on_shutdown_owner(void) {
  return lifecycle_on_owner(GW_HOST_READY);
}

struct host_shutdown {
  JNIEnv *env;
  struct gw_loader_error error;
};

static enum gw_host_loader_stop stop_loader(void *opaque) {
  struct host_shutdown *shutdown = opaque;
  if (gw_loader_stop(&shutdown->error) == GW_OK) {
    return GW_HOST_LOADER_STOPPED;
  }
  printf("LOADER_BACKEND teardown_refused=%s\n", shutdown->error.message);
  return shutdown->error.code == GW_E_BUSY ? GW_HOST_LOADER_BUSY
                                           : GW_HOST_LOADER_UNSAFE;
}

static int restore_vm(void *opaque) {
#ifdef __ANDROID__
  (void)opaque;
#else
  struct host_shutdown *shutdown = opaque;
  if (use_vm_adapter &&
      vm_adapter->restore(shutdown->env, &shutdown->error) != GW_OK) {
    printf("LOADER_BACKEND adapter_restore_failed=%s\n",
           shutdown->error.message);
    return 0;
  }
#endif
  return 1;
}

static int join_host_threads(void *opaque) {
  struct host_shutdown *shutdown = opaque;
  gw_image_policy_finish(&image_policy, shutdown->env);
  atomic_store(&gw_host_bridge->running, 0);
  fb_event_notify(&gw_host_bridge->host_control);
  for (int i = 0; i < fb_context_capacity(gw_host_bridge); i++) {
    fb_event_notify(&fb_context_at(gw_host_bridge, i)->host_event);
    fb_event_notify(&fb_context_at(gw_host_bridge, i)->guest_event);
  }

  if (pthread_join(controller, NULL)) {
    return 0;
  }
  for (int i = 1; i < fb_context_capacity(gw_host_bridge); i++) {
    struct host_slot *slot = host_slot(i, 0);
    if (slot && slot->helper_live) {
      if (pthread_join(slot->helper, NULL)) {
        return 0;
      }
      slot->helper_live = 0;
    }
  }
  return 1;
}

static void release_host_resources(void *opaque) {
  const struct host_shutdown *shutdown = opaque;
  JNIEnv *env = shutdown->env;
  fh_array_copy_finish();
  fh_bindings_finish();
  sweep_ids(env, 1);
  if (gw_host_helper_class) {
    (*env)->DeleteGlobalRef(env, gw_host_helper_class);
    gw_host_helper_class = NULL;
  }
  pthread_setspecific(context_key, NULL);
  pthread_key_delete(context_key);
  gw_host_current = NULL;
}

static const struct gw_host_shutdown_ops shutdown_ops = {
    stop_loader, restore_vm, join_host_threads, release_host_resources,
    gw_dlopen_quarantine};

/* The lifecycle owner must stop producers before this quiescence check.
   The published bridge mapping stays pinned after teardown. */
int full_host_shutdown(void) {
  if (!fh_on_shutdown_owner() || pthread_rwlock_trywrlock(&context_lifetime)) {
    return JNI_ERR;
  }
  if (!shutdown_contexts_idle()) {
    pthread_rwlock_unlock(&context_lifetime);
    return JNI_ERR;
  }
  struct host_shutdown shutdown = {.env = gw_host_current->env};
  int result = gw_host_lifecycle_shutdown(&shutdown, &shutdown_ops);
  pthread_rwlock_unlock(&context_lifetime);
  if (result == JNI_OK) {
    printf("FULL_HOST_SHUTDOWN helpers_joined=1 id_cache_weak=0\n");
  }
  return result;
}
