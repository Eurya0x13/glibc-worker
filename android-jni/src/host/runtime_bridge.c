#define _GNU_SOURCE
#include <pthread.h>
#include "runtime_bridge.h"
#include "jni_vm_adapter.h"
#include "domain_runtime.h"
#include "dlopen_backend.h"
#include "signal-relay.h"
#include <errno.h>
#if defined(__ANDROID__) && defined(__aarch64__)
#include "borrowed-platform.h"
#endif

#if GW_BAMBOO_CARRIER
#if !GW_DIRECT_HANDOFF
#error BambooJDK carriers require direct handoff
#endif
#include "array_copy_abi.h"
#include "direct_callout.h"
#include "jni_capabilities.h"

static struct {
  gw_jni_slot_router_v1 slots, arrays;
  gw_jni_peer_router_v1 peer;
} routers;
static pthread_mutex_t router_lock = PTHREAD_MUTEX_INITIALIZER;
extern gw_jni_peer_router_v1 gw_active_peer_router __attribute__((visibility("hidden")));
gw_jni_slot_router_v1 gw_active_slot_router __attribute__((visibility("hidden")));
extern const struct gw_jni_route_slot_v1 gw_host_vm_slots[GW_JNI_MAX_SLOTS]
    __attribute__((visibility("hidden")));
const struct gw_jni_route_slot_v1 *gw_active_vm_slots
    __attribute__((visibility("hidden"))) = gw_host_vm_slots;

/* Called once before publishing any carrier. With VM-owned storage, every
 * Elements pair can call the live VM table directly. All other slots,
 * including Critical and Region, keep their original entry points. */
int fh_enable_vm_array_cache(void) {
  gw_jni_slot_router_v1 change = routers.arrays;
  static struct gw_jni_route_slot_v1 slots[GW_JNI_MAX_SLOTS];
  memcpy(slots, gw_host_vm_slots, sizeof slots);
  for (size_t i = offsetof(struct JNINativeInterface, GetBooleanArrayElements);
       i <= offsetof(struct JNINativeInterface, ReleaseDoubleArrayElements);
       i += sizeof(void *)) {
    slots[i / sizeof(void *)] = (struct gw_jni_route_slot_v1){gw_host_vm_callout, i};
  }
  gw_active_vm_slots = slots;
  gw_active_slot_router = change;
  return 1;
}

/* Publish the tuple as a unit. A retry may offer only the same VM. */
int gw_jni_set_carrier_router_v1(gw_jni_slot_router_v1 slots,
                                 gw_jni_slot_router_v1 arrays,
                                 gw_jni_peer_router_v1 peer) {
  if (!slots || !arrays || !peer) return EINVAL;
  pthread_mutex_lock(&router_lock);
  int status = 0;
  if (!routers.slots) {
    routers.slots = slots;
    routers.arrays = arrays;
    routers.peer = peer;
  } else if (routers.slots != slots || routers.arrays != arrays ||
             routers.peer != peer) {
    status = EBUSY;
  }
  pthread_mutex_unlock(&router_lock);
  return status;
}
#endif

static int owned_runtime, owned_relay;
static atomic_flag runtime_operation = ATOMIC_FLAG_INIT;
extern int gw_guest_fds_attach(struct gw_guest_fd_state *)
    __attribute__((weak));

static int start_borrowed(JNIEnv *env, const struct gw_host_runtime_config *c) {
#ifdef GW_DOMAIN_NONLOCAL
  (void)env;
  (void)c;
  return ENOTSUP;
#else
  unsigned options =
      c->version == GW_HOST_RUNTIME_CONFIG_V3 ? c->borrowed_options : 0;
  if ((c->version != GW_HOST_RUNTIME_CONFIG_V3 && c->guest_notification) ||
      (options & ~GW_HOST_BORROWED_X18) || c->signals ||
      (c->bridge->flags & GW_HOST_DIRECT_IMAGES)) {
    return EINVAL;
  }
#if !defined(__ANDROID__) || !defined(__aarch64__)
  if (options) {
    return ENOTSUP;
  }
#endif
  if (full_host_state() != GW_HOST_NEW || owned_runtime) {
    return EALREADY;
  }
#if GW_BAMBOO_CARRIER
  const uint32_t required = GW_HOST_VM_ENV | GW_HOST_VM_HANDLES;
  if ((c->bridge->flags & (required | GW_HOST_VM_ADAPTER)) != required ||
      !(options & GW_HOST_BORROWED_X18)) return EINVAL;
  pthread_mutex_lock(&router_lock);
  gw_active_slot_router = routers.slots;
  gw_active_peer_router = routers.peer;
  pthread_mutex_unlock(&router_lock);
  if (!gw_active_slot_router) return ENOTSUP;
#else
  if (c->bridge->flags & (GW_HOST_VM_ENV | GW_HOST_VM_HANDLES)) return ENOTSUP;
#endif
  if (full_host_start(&session.bridge, env, c->bridge) != JNI_OK) {
    return EIO;
  }

  owned_runtime = 1;
  int error = 0;
#if defined(__ANDROID__) && defined(__aarch64__)
  if (options & GW_HOST_BORROWED_X18) {
    error = gw_borrowed_platform_install();
    gw_domain_borrowed_x18 = !error;
  }
#endif
  if (!error) {
    error =
        domain_owner_start(c->loader_path, c->library_path, c->service_path, 1);
  }
  if (!error && full_host_ready(&gw_jni_startup) != JNI_OK) {
    error = EPROTO;
  }
  if (error) {
#if defined(__ANDROID__) && defined(__aarch64__)
    if (gw_domain_borrowed_x18 && gw_borrowed_platform_restore()) {
      error = EIO;
    }
#endif
    gw_dlopen_quarantine();
  }
  return error;
#endif
}

static int start_runtime(JNIEnv *env, const struct gw_host_runtime_config *c) {
  int borrowed = c && c->backend == GW_EXECUTION_BORROWED_CARRIER;
  if (!env || !c ||
      (c->version != GW_HOST_RUNTIME_CONFIG_V1 &&
       c->version != GW_HOST_RUNTIME_CONFIG_V2 &&
       c->version != GW_HOST_RUNTIME_CONFIG_V3) ||
      c->size != sizeof *c ||
      (c->version == GW_HOST_RUNTIME_CONFIG_V1 && c->reserved) ||
      (!borrowed && c->version == GW_HOST_RUNTIME_CONFIG_V3 && c->reserved) ||
      !c->loader_path || !*c->loader_path || !c->library_path ||
      !*c->library_path || !c->service_path || !*c->service_path ||
      !c->bridge || (!borrowed && c->backend != GW_EXECUTION_SAME_THREAD)) {
    return EINVAL;
  }

#if GW_BAMBOO_CARRIER
  if (!borrowed) return ENOTSUP;
#elif defined(__ANDROID__) && defined(__aarch64__)
  if (borrowed) return ENOTSUP;
#endif
  if (borrowed) {
    return start_borrowed(env, c);
  }
  if (c->bridge->flags & (GW_HOST_VM_ENV | GW_HOST_VM_HANDLES)) return ENOTSUP;

  int error = gw_signal_contract_validate(c->signals);
  if (error) {
    return error;
  }
  if (c->guest_notification) {
    if (c->guest_notification < (unsigned)SIGRTMIN ||
        c->guest_notification > 62 ||
        (c->signals->host_reserved &
         (UINT64_C(1) << (c->guest_notification - 1)))) {
      return EINVAL;
    }
#ifdef GW_DOMAIN_NONLOCAL
    if (!signal_router_fault_notifications() || !gw_nonlocal_ready()) {
      return ENOTSUP;
    }
#else
    return ENOTSUP;
#endif
  }

  /* The native Host prepares its signal router before loading the VM. */
  if (!signal_router_enabled() ||
      c->signals->host_reserved != signal_router_reserved()) {
    return EBUSY;
  }
  error = signal_router_guest_ready();
  if (error) {
    return error;
  }
  if (full_host_state() != GW_HOST_NEW || owned_runtime) {
    return EALREADY;
  }

  size_t signal_page_size = 0;
#ifdef GW_DOMAIN_NONLOCAL
  if (c->guest_notification) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0 || page > 65536 || (65536 % page)) {
      return ENOTSUP;
    }
    signal_page_size = (size_t)page;
  }
#endif

  /* Claim the bridge before publishing transport settings or installing
   * any Guest routes. An invalid preclaim configuration leaves NEW. */
  if (full_host_start(&session.bridge, env, c->bridge) != JNI_OK) {
    return EIO;
  }
  owned_runtime = 1;

  session.guest_notification = (int)c->guest_notification;
  session.reserved_signals = c->signals->host_reserved;
  session.note_guest = signal_note_guest_thread;
  session.guest_thread = signal_guest_lifecycle;
  session.signal_page_size = signal_page_size;
#ifdef GW_DOMAIN_NONLOCAL
  session.bind_guest_kernel = signal_guest_kernel_bind;
  session.quarantine_signals = signal_router_quarantine;
  if (signal_page_size) {
    session.signal_call = domain_guest_signal_call;
    session.signal_select_host = signal_guest_select_host;
    session.signal_prepare_retire = signal_guest_prepare_retire;
  }
#endif

  if (!signal_host_relay_running()) {
    error = signal_host_relay_start();
    owned_relay = !error;
  }
#ifdef GW_DOMAIN_NONLOCAL
  if (!error) {
    error = signal_router_route_host_setxid();
  }
#endif
  if (!error) {
    error = signal_router_guest_faults();
  }
#ifdef GW_DOMAIN_NONLOCAL
  if (!error && session.guest_notification) {
    error = signal_guest_kernel_notify_enable(session.guest_notification,
                                              gw_domain_signal_notification);
  }
#endif

  if (!error) {
    error =
        domain_owner_start(c->loader_path, c->library_path, c->service_path, 0);
  }
  if (!error && session.guest_fds && gw_guest_fds_attach) {
    error = gw_guest_fds_attach(session.guest_fds);
  }
  if (!error && full_host_ready(&gw_jni_startup) != JNI_OK) {
    error = EPROTO;
  }

  if (error) {
    gw_dlopen_quarantine();
  }

  return error;
}

static int shutdown_runtime(void) {
  enum gw_host_state state = full_host_state();
  if (state == GW_HOST_QUARANTINED || signal_router_error()) {
    gw_dlopen_quarantine();
    return EIO;
  }
  if (!owned_runtime) {
    return EINVAL;
  }
  if (state == GW_HOST_STOPPED) {
    return EALREADY;
  }
  if (!fh_on_shutdown_owner() || signal_host_retirement_busy() ||
      signal_host_relay_busy()) {
    return EBUSY;
  }

#if defined(__ANDROID__) && defined(__aarch64__)
  if (gw_domain_borrowed_x18 && gw_borrowed_platform_verify()) {
    gw_dlopen_quarantine();
    return EIO;
  }
#endif

  if (session.guest_notification) {
    int error = owner_command(NULL, JNI_DOMAIN_CHECK_STOP);
    if (error == EBUSY) {
      return error;
    }
    if (error) {
      gw_dlopen_quarantine();
      return signal_router_quarantine();
    }
  }

  if (full_host_shutdown() != JNI_OK) {
    return full_host_state() == GW_HOST_QUARANTINED ? EIO : EBUSY;
  }

  int error = owner_command(NULL, JNI_DOMAIN_STOP);
#if defined(__ANDROID__) && defined(__aarch64__)
  if (!error && gw_domain_borrowed_x18) {
    error = gw_borrowed_platform_restore();
  }
#endif
  if (!error && owned_relay) {
    error = signal_host_relay_stop();
    if (!error) {
      owned_relay = 0;
    }
  }
  if (error) {
    gw_dlopen_quarantine();
    return signal_router_quarantine();
  }

  return 0;
}

static int enter_operation(int *cancel_state) {
#ifndef __ANDROID__
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, cancel_state);
#else
  (void)cancel_state;
#endif
  if (!atomic_flag_test_and_set_explicit(&runtime_operation,
                                         memory_order_acquire)) {
    return 1;
  }
#ifndef __ANDROID__
  pthread_setcancelstate(*cancel_state, NULL);
#endif
  return 0;
}

static void leave_operation(int cancel_state) {
  atomic_flag_clear_explicit(&runtime_operation, memory_order_release);
#ifndef __ANDROID__
  pthread_setcancelstate(cancel_state, NULL);
#else
  (void)cancel_state;
#endif
}

int gw_host_runtime_start(JNIEnv *env, const struct gw_host_runtime_config *c) {
  int cancel_state = 0;
  if (!enter_operation(&cancel_state)) {
    return EBUSY;
  }

  int error = start_runtime(env, c);
  leave_operation(cancel_state);
  return error;
}

int gw_host_runtime_release_thread(void) {
  return fh_release_application_context(NULL);
}

int gw_host_runtime_detach_v1(JNIEnv *env) {
  return env ? fh_release_application_context(env) : EINVAL;
}

int gw_host_runtime_borrowed_signal_x18(uintptr_t *saved) {
#if defined(__ANDROID__) && defined(__aarch64__)
  return gw_borrowed_platform_signal_x18(saved);
#else
  (void)saved;
  return ENOTSUP;
#endif
}

int gw_host_runtime_shutdown(void) {
  int cancel_state = 0;
  if (!enter_operation(&cancel_state)) {
    return EBUSY;
  }

  int error = shutdown_runtime();
  leave_operation(cancel_state);
  return error;
}
