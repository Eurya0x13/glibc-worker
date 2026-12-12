#pragma once
/* Private same-thread transport shared by the installed runtime and fixtures.
 */
#include "domain_transport.h"
#include "host_internal.h"
#include "direct_handoff.h"
#include "loader_image.h"
#include "signals.h"
#include "signal-router.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define DOMAIN_INTERNAL __attribute__((visibility("hidden")))
#ifdef GW_DOMAIN_NONLOCAL
#include "nonlocal.h"

struct gw_domain_rpc_scope {
  struct gw_nonlocal_scope unwind;
  struct gw_domain_rpc_scope *volatile previous;
  void *volatile guest_checkpoint;
  const void *volatile previous_guard;
};

DOMAIN_INTERNAL void gw_domain_rpc_enter(struct gw_domain_rpc_scope *);
DOMAIN_INTERNAL void gw_domain_rpc_guard(struct gw_domain_rpc_scope *, int);
DOMAIN_INTERNAL int gw_domain_rpc_leave(struct gw_domain_rpc_scope *, uint64_t);
DOMAIN_INTERNAL int gw_domain_rpc_recoverable(void);
DOMAIN_INTERNAL void gw_domain_signal_notification(int, siginfo_t *, void *);
#endif
extern DOMAIN_INTERNAL struct jni_domain_session session;
extern DOMAIN_INTERNAL struct gw_jni_bootstrap gw_jni_startup;
extern DOMAIN_INTERNAL _Atomic int domains_created, domains_finished;
extern DOMAIN_INTERNAL _Atomic int fail_next_context, expected_errors;
#if defined(__ANDROID__) && defined(__aarch64__)
#include "borrowed_admission.h"
#include "dlopen_backend.h"

extern DOMAIN_INTERNAL int gw_domain_borrowed_x18;
#if GW_DIRECT_HANDOFF
struct gw_borrowed_host_stack;

struct gw_carrier_fast_tls {
  struct host_context *host;
  struct jni_domain_context *domain;
  struct gw_borrowed_host_stack *borrowed_stack;
  struct gw_borrowed_carrier_state *borrowed_carrier;
  void *binding_thread;
  void *module_thread;
  uint64_t epoch_next;
  uint64_t epoch_end;
  const _Atomic uint8_t *quarantined;
  const _Atomic int *router_error;
  const _Atomic int *platform_error;
  _Atomic uintptr_t *platform_tp_slot;
  struct gw_borrowed_admission *admission;
};

extern DOMAIN_INTERNAL __thread struct gw_carrier_fast_tls gw_carrier_tls;
DOMAIN_INTERNAL int gw_domain_fast_enter_slow(struct gw_carrier_fast_tls *tls,
                                              enum gw_borrowed_plan plan,
                                              struct fb_context *reader);

static inline int gw_domain_fast_enter_tls(struct gw_carrier_fast_tls *tls,
                                           uintptr_t *out_platform_tp) {
  int damaged =
      __builtin_expect(tls->router_error != NULL, 1)
          ? atomic_load_explicit(tls->router_error, memory_order_relaxed)
          : signal_router_error();
  if (__builtin_expect(tls->platform_error != NULL, 1)) {
    damaged |= atomic_load_explicit(tls->platform_error, memory_order_relaxed);
  }
  if (__builtin_expect(damaged, 0)) {
    gw_dlopen_quarantine();
    return GW_E_QUARANTINED;
  }
  struct jni_domain_context *ctx = tls->domain;
  if (__builtin_expect(!ctx || !ctx->guest_env, 0)) {
    return GW_E_BRIDGE;
  }
  struct gw_borrowed_admission *adm = tls->admission;
  if (__builtin_expect(adm != NULL, 1)) {
    /* A synchronous reentry already has a published reader. Only the
       outermost call participates in writer admission and notification. */
    struct gw_borrowed_carrier_state *carrier = tls->borrowed_carrier;
    if (carrier->calls) {
      carrier->calls++;
    } else {
      enum gw_borrowed_plan plan = gw_borrowed_fast_enter(
          adm, carrier, GW_BORROWED_READ, 0, ctx->direct_context);
      if (__builtin_expect(plan != GW_BORROWED_ENTERED, 0)) {
        int err = gw_domain_fast_enter_slow(tls, plan, ctx->direct_context);
        if (err) {
          return err;
        }
      }
    }
  }
  _Atomic uintptr_t *slot = tls->platform_tp_slot;
  if (__builtin_expect(slot != NULL, 1)) {
    uintptr_t prev = atomic_load_explicit(slot, memory_order_relaxed);
    if (__builtin_expect(!prev, 1)) {
      atomic_store_explicit(slot, (uintptr_t)__builtin_thread_pointer(),
                            memory_order_release);
    }
    *out_platform_tp = prev;
  } else {
    *out_platform_tp = 0;
  }
  return 0;
}

static inline void gw_domain_fast_leave_tls(struct gw_carrier_fast_tls *tls,
                                            uintptr_t platform_tp) {
  _Atomic uintptr_t *slot = tls->platform_tp_slot;
  if (__builtin_expect(slot != NULL && !platform_tp, 1)) {
    atomic_store_explicit(slot, 0, memory_order_release);
  }
  struct gw_borrowed_admission *adm = tls->admission;
  if (__builtin_expect(adm != NULL, 1)) {
    struct gw_borrowed_carrier_state *carrier = tls->borrowed_carrier;
    if (carrier->calls > 1) {
      carrier->calls--;
    } else {
      gw_borrowed_leave(adm, carrier, GW_BORROWED_READ);
    }
  }
}
#endif
#endif
DOMAIN_INTERNAL int gw_domain_host_active(void);
DOMAIN_INTERNAL int gw_domain_borrowed(void);
DOMAIN_INTERNAL int gw_domain_call_begin(struct fb_context *);
DOMAIN_INTERNAL void gw_domain_call_end(void);
DOMAIN_INTERNAL int gw_domain_loader_begin(void);
uint64_t gw_domain_loader_epoch(void);
DOMAIN_INTERNAL int gw_domain_loader_wait(void);
DOMAIN_INTERNAL void gw_domain_loader_end(void);
DOMAIN_INTERNAL int gw_domain_release_context(void);
DOMAIN_INTERNAL int owner_command(struct jni_domain_context *, int operation);
DOMAIN_INTERNAL int gw_domain_owner_lookup(struct fb_call *);
DOMAIN_INTERNAL int domain_owner_start(const char *, const char *, const char *,
                                       int borrowed);

#define REQUIRE(x)                                                        \
  do {                                                                    \
    if (!(x)) {                                                           \
      fprintf(stderr, "JNI_DOMAIN_FAILURE source=%s line=%d\n", __FILE__, \
              __LINE__);                                                  \
      fflush(stdout);                                                     \
      _exit(126);                                                         \
    }                                                                     \
  } while (0)
