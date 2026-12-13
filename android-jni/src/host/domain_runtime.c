#define _GNU_SOURCE
#include "domain_runtime.h"
#include "jni_vm_adapter.h"
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
extern gw_jni_env_router_v1 gw_active_env_router __attribute__((visibility("hidden")));
extern gw_jni_slot_router_v1 gw_active_slot_router __attribute__((visibility("hidden")));
extern const struct gw_jni_route_slot_v1 *gw_active_vm_slots
    __attribute__((visibility("hidden")));
_Static_assert(offsetof(struct domain, saved[23]) == 208 &&
                   offsetof(struct domain, saved[24]) == 216,
               "VM callout environment and table offsets");
#endif
#include "borrowed_reader.h"
#include "direct_handoff.h"
#include "dlopen_backend.h"
#include "loader_backend_internal.h"
#include "nonlocal-mask.h"
#include "signal_channel.h"
#include "owner_bootstrap.h"
#include <time.h>
#include <errno.h>
#if defined(__ANDROID__) && defined(__aarch64__)
#include "borrowed-platform.h"
#endif
#ifdef GW_DOMAIN_NONLOCAL
#include "signal-stack.h"
#endif
extern void domain_start(void);
extern __typeof__(gw_host_futex_wait) gw_host_futex_wait __attribute__((weak));
struct jni_domain_session session;
struct gw_jni_bootstrap gw_jni_startup;
static pthread_mutex_t owner_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t borrowed_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t borrowed_changed = PTHREAD_COND_INITIALIZER;
static _Thread_local struct jni_domain_context *current;
static _Thread_local struct signal_slot *current_signal;
_Atomic int domains_created, domains_finished;
_Atomic int fail_next_context, expected_errors;
static _Thread_local int host_tls;
#if defined(__ANDROID__) && defined(__aarch64__)
int gw_domain_borrowed_x18;
static _Thread_local struct gw_borrowed_host_stack borrowed_stack;
#endif

static void switch_to_guest(struct exchange *e) {
#if defined(__ANDROID__) && defined(__aarch64__)
  if (gw_domain_borrowed_x18) {
    gw_borrowed_platform_swap(&e->host, &e->guest, &borrowed_stack);
    return;
  }
#endif
  e->swap(&e->host, &e->guest);
}

#ifdef GW_DOMAIN_NONLOCAL
int gw_domain_rpc_recoverable(void) {
  return current && current->abort_checkpoint;
}

void gw_domain_rpc_enter(struct gw_domain_rpc_scope *scope) {
  REQUIRE(current && current->abort_checkpoint);
  scope->previous = current->host_rpc;
  scope->guest_checkpoint = current->abort_checkpoint;
  scope->previous_guard = current->host_guard;
  current->host_rpc = scope;
  gw_nonlocal_enter(&scope->unwind);
  gw_domain_rpc_guard(scope, 1);
}

void gw_domain_rpc_guard(struct gw_domain_rpc_scope *scope, int guarded) {
  REQUIRE(current->host_rpc == scope);
  scope->unwind.guarded = guarded;
  current->host_guard = guarded ? scope : scope->previous_guard;
}

int gw_domain_rpc_leave(struct gw_domain_rpc_scope *scope, uint64_t host_mask) {
  REQUIRE(current->host_rpc == scope);
  current->host_rpc = scope->previous;
  current->host_guard = scope->previous_guard;
  int resume = current->jump_record &&
               current->jump_target == scope->guest_checkpoint &&
               !gw_nonlocal_pending();
  if (resume) {
    /* Keep delivery masked between retiring the Host RPC and committing the
     * Guest restore. A second transfer cannot abandon half a transaction. */
    current->jump_host_mask = host_mask;
    current->jump_resume = 1;
  }
  gw_nonlocal_leave(&scope->unwind);
  return resume;
}

static void route_guest_jump(void) {
  if (current->jump_signal_target) {
    signal_guest_resume(current->jump_signal_target, session.signal_resume);
  }
  struct gw_domain_rpc_scope *scope = current->host_rpc;
  while (scope && scope->guest_checkpoint != current->jump_target) {
    scope = scope->previous;
  }
  REQUIRE(scope && current->jump_record);
  gw_nonlocal_route(&scope->unwind);
}

/* Called on the restored Host command stack, with asynchronous delivery
 * blocked by the native unwind coordinator. The Guest lands through its own
 * libc on a live dispatcher checkpoint and runs normal bridge cleanup. */
void gw_domain_abort_call(struct fb_call *call, int sequence) {
  struct jni_domain_context *c = current;
  REQUIRE(c);
  if (atomic_load_explicit(&call->response, memory_order_acquire) == sequence) {
    return; /* Guest already retired this invocation. */
  }
  if (!c->executing_guest && c->abort_call != call) {
    /* Only this carrier can execute the posted command. It has not entered
     * Guest yet, so cancel the publication before Guest can observe it. An
     * outer Guest checkpoint is not the checkpoint of this request. */
    atomic_store_explicit(&call->response, sequence, memory_order_release);
    return;
  }
  REQUIRE(c->abort_call == call && c->abort_checkpoint && c->abort_entry);
  if (!c->executing_guest && c->guest_rpc_owner == c->abort_checkpoint) {
    /* Its Host RPC has already retired while walking the Host suffix. Let
     * the suspended Guest exchange retire its own stack scopes and metrics
     * before aborting this invocation through the owning libc. */
    c->abort_resume = 1;
    gw_signal_stack_get(&c->exchange.host_altstack);
    c->exchange.swap(&c->exchange.host, &c->exchange.guest);
    gw_signal_stack_set(&c->exchange.host_altstack);
    return;
  }
  if (c->executing_guest) {
    uint64_t logical = session.guest_notification
                           ? session.guest_virtual_signals
                           : session.reserved_signals;
    c->guest_mask = (c->exchange.interrupted_guest_mask & ~logical) |
                    (c->guest_mask & logical);
    c->guest_altstack = c->exchange.interrupted_guest_altstack;
  }
  struct domain abort = c->exchange.guest;
  const struct gw_domain_controls interrupted = {
      .fp = {c->exchange.interrupted_control[0],
             c->exchange.interrupted_control[1]},
      .platform = c->exchange.interrupted_control[2]};
  gw_domain_restart(&abort, c->abort_stack + 65536, (uintptr_t)domain_start,
                    (uintptr_t)c, (uintptr_t)c->abort_entry, &interrupted);
  /* A Host AUTODISARM handler may leave its stack disabled or install another
   * stack before jumping. Keep that actual Host state across Guest abort. */
  gw_signal_stack_get(&c->exchange.host_altstack);
  c->exchange.swap(&c->exchange.host, &abort);
  gw_signal_stack_set(&c->exchange.host_altstack);
  c->executing_guest = 0;
}
#endif

int adoption_signal_check(struct signal_slot *slot) {
  return slot->exchange->host_tls == (uintptr_t)&host_tls &&
         slot->exchange->host_tid == syscall(SYS_gettid);
}

int gw_domain_host_active(void) {
  return current != NULL;
}

int gw_domain_borrowed(void) {
  return (gw_jni_startup.required & GW_DOMAIN_CAP_BORROWED) != 0;
}

static void borrowed_lock(void) {
  pthread_mutex_lock(&borrowed_gate);
}

static void borrowed_broadcast(void) {
  pthread_cond_broadcast(&borrowed_changed);
}

static void borrowed_unlock(void) {
  pthread_mutex_unlock(&borrowed_gate);
}

static _Noreturn void bad_borrowed_leave(void) {
  REQUIRE(0);
}

static const struct gw_borrowed_lock_ops borrowed_locks = {
    .lock = borrowed_lock,
    .broadcast = borrowed_broadcast,
    .unlock = borrowed_unlock,
    .bad_leave = bad_borrowed_leave};

_Static_assert(sizeof(struct gw_borrowed_carrier_state) == 16 &&
                   offsetof(struct gw_borrowed_carrier_state, reader) == 8 &&
                   sizeof(struct gw_borrowed_admission) == 48 &&
                   offsetof(struct gw_borrowed_admission, carriers) == 16,
               "borrowed carrier Zig admission ABI");
_Static_assert(offsetof(struct fb_context, borrowed_registered) ==
                       offsetof(struct fb_context, borrowed_active) + 4 &&
                   offsetof(struct fb_context, borrowed_next) ==
                       offsetof(struct fb_context, borrowed_active) + 8 &&
                   offsetof(struct fb_context, borrowed_active) %
                           _Alignof(struct fb_context *) ==
                       0,
               "borrowed reader layout inside the shared context");

static struct gw_borrowed_admission borrowed_admission = {
    .reader_offset = offsetof(struct fb_context, borrowed_active),
    .transport_epoch = &session.borrowed_tls_epoch,
    .locks = &borrowed_locks};
static _Thread_local struct gw_borrowed_carrier_state borrowed_carrier;

/* ELF mutations need idle foreign carriers until the owner refreshes TLS.
   Only retirement and thread exit may wait. Keep pthread_cond_wait on the C
   stack so libc still owns cancellation at that boundary. */
static int borrowed_begin_with(struct gw_borrowed_carrier_state *carrier,
                               enum gw_borrowed_mode mode, int wait,
                               struct fb_context *reader) {
  if (!gw_domain_borrowed()) {
    return 0;
  }

  enum gw_borrowed_plan plan = mode == GW_BORROWED_READ
      ? gw_borrowed_read_begin(&borrowed_admission, carrier, reader, wait)
      : gw_borrowed_fast_enter(&borrowed_admission, carrier, mode, wait, reader);
  if (__builtin_expect(plan == GW_BORROWED_ENTERED, 1)) {
    return 0;
  }

  enum gw_borrowed_attempt attempt = plan == GW_BORROWED_WAIT_LOCKED
                                         ? GW_BORROWED_BEGIN_WAIT
                                         : GW_BORROWED_NO_WAIT;
  borrowed_lock();
  int result;
  while ((result = gw_borrowed_enter_locked(&borrowed_admission, carrier, mode,
                                            attempt, reader)) ==
         GW_BORROWED_RETRY) {
    pthread_cond_wait(&borrowed_changed, &borrowed_gate);
    attempt = GW_BORROWED_RESUME_WAIT;
  }
  borrowed_unlock();
  return result;
}

static int borrowed_begin(enum gw_borrowed_mode mode, int wait,
                          struct fb_context *reader) {
  return borrowed_begin_with(&borrowed_carrier, mode, wait, reader);
}

static void borrowed_end(enum gw_borrowed_mode mode) {
  if (gw_domain_borrowed()) {
    if (mode == GW_BORROWED_READ) {
      gw_borrowed_read_end(&borrowed_admission, &borrowed_carrier);
    } else {
      gw_borrowed_leave(&borrowed_admission, &borrowed_carrier, mode);
    }
  }
}

int gw_domain_call_begin(struct fb_context *reader) {
  return borrowed_begin(GW_BORROWED_READ, 0, reader);
}

void gw_domain_call_end(void) {
  borrowed_end(GW_BORROWED_READ);
}

uint64_t gw_domain_loader_epoch(void) {
  return gw_borrowed_current_epoch(&borrowed_admission, &borrowed_carrier);
}

int gw_domain_loader_begin(void) {
  return borrowed_begin(GW_BORROWED_WRITE, 0, NULL);
}

/* The retirement worker runs outside the VM loader monitor. */
int gw_domain_loader_wait(void) {
  return borrowed_begin(GW_BORROWED_WRITE, 1, NULL);
}

void gw_domain_loader_end(void) {
  borrowed_end(GW_BORROWED_WRITE);
}

static int reject_damaged_router(struct fb_call *call, int sequence) {
  int damaged = signal_router_error();
#if defined(__ANDROID__) && defined(__aarch64__)
  damaged |= gw_domain_borrowed_x18 && gw_borrowed_platform_error();
#endif
  if (!damaged) {
    return 0;
  }

  /* This is an ordinary Host boundary, never the asynchronous signal route.
   * Quarantine may lock the loader. Do not resume a partially active Guest or
   * reclaim its image/resources after an uncertain signal-state transition. */
  gw_dlopen_quarantine();
  call->error = GW_E_QUARANTINED;
  call->result = (jvalue){0};
  snprintf(call->diagnostic, sizeof call->diagnostic,
           "Host signal router quarantined; discard process");
  atomic_store_explicit(&call->response, sequence, memory_order_release);
  return 1;
}

#ifdef GW_DOMAIN_NONLOCAL
static void release_signal_stack(void *argument) {
  struct jni_domain_signal *activation = argument;
  if (syscall(SYS_munmap, activation->mapping, activation->mapping_size)) {
    signal_router_quarantine();
  }
  activation->mapping = NULL;
}

static int run_parked_signal(struct jni_domain_context *c, void *frame) {
  const size_t size = 65536, page = session.signal_page_size;
  struct gw_signal_suspension suspended;
  int kernel = signal_guest_suspended(current_signal, &suspended);
  if (!kernel) {
    if (!c->parked_guest) {
      return ESRCH;
    }
    suspended =
        (struct gw_signal_suspension){.frame = c->parked_guest,
                                      .state = c->exchange.guest,
                                      .alternate = c->guest_altstack,
                                      .stack_floor = c->exchange.guest.sp};
  }

  struct jni_domain_signal activation = {.carrier = c,
                                         .frame = suspended.frame,
                                         .stack_floor = suspended.stack_floor,
                                         .kernel_frame = kernel,
                                         .mapping_size = size + 2 * page};
  activation.mapping =
      (void *)syscall(SYS_mmap, NULL, activation.mapping_size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (activation.mapping == MAP_FAILED) {
    return errno;
  }
  void *stack = (char *)activation.mapping + page;
  if (syscall(SYS_mprotect, stack, size, PROT_READ | PROT_WRITE)) {
    int error = errno;
    release_signal_stack(&activation);
    return error;
  }

  struct gw_signal_execution execution;
  activation.execution = &execution;
  const struct gw_signal_execution_config config = {
      .stack = stack,
      .stack_size = size,
      .abort_stack = (void *)c->abort_stack,
      .abort_stack_size = 65536,
      .alternate = suspended.alternate,
      .swap = c->exchange.swap,
      .invoke = session.signal_invoke,
      .finish = session.signal_finish,
      .release_host = release_signal_stack,
      .argument = &activation,
      .carrier_mask = &activation.carrier_mask};
  int error = gw_signal_execution_from_saved(
      &execution, &config, &suspended.state, &session.signal_entries);
  if (!error) {
    error = signal_guest_execute(&execution, frame);
  }
  if (activation.mapping) {
    release_signal_stack(&activation);
  }
  return error;
}

void gw_domain_signal_notification(int number, siginfo_t *packet, void *frame) {
  struct jni_domain_context *c = current;
  if (!c || !current_signal || !current_signal->guest_async ||
      number != session.guest_notification || packet->si_code != SI_QUEUE ||
      packet->si_pid != getpid() ||
      (uintptr_t)packet->si_value.sival_ptr != session.signal_cookie) {
    signal_guest_notification_discard(frame);
    return;
  }
  int error = run_parked_signal(c, frame);
  if (error == ECANCELED && c->jump_record) {
    route_guest_jump();
  }
  if (error) {
    signal_router_quarantine();
  }
}
#endif

#if GW_DIRECT_HANDOFF
#if defined(__ANDROID__) && defined(__aarch64__)
__thread struct gw_carrier_fast_tls gw_carrier_tls;

extern void gw_arm64_callin_command(struct jni_domain_context *,
                                    void (*)(struct fb_call *),
                                    struct fb_call *);

__attribute__((noinline, cold)) int gw_domain_fast_enter_slow(
    struct gw_carrier_fast_tls *tls, enum gw_borrowed_plan plan,
    struct fb_context *reader) {
  enum gw_borrowed_attempt attempt = plan == GW_BORROWED_WAIT_LOCKED
                                         ? GW_BORROWED_BEGIN_WAIT
                                         : GW_BORROWED_NO_WAIT;
  borrowed_lock();
  int result;
  while ((result = gw_borrowed_enter_locked(
              &borrowed_admission, tls->borrowed_carrier, GW_BORROWED_READ,
              attempt, reader)) == GW_BORROWED_RETRY) {
    pthread_cond_wait(&borrowed_changed, &borrowed_gate);
    attempt = GW_BORROWED_RESUME_WAIT;
  }
  borrowed_unlock();
  return result ? GW_E_BUSY : 0;
}
#endif

int gw_domain_command_direct(struct host_context *host, struct fb_call *call) {
  int damaged = signal_router_error();
#if defined(__ANDROID__) && defined(__aarch64__)
  damaged |= gw_domain_borrowed_x18 && gw_borrowed_platform_error();
#endif
  if (damaged) {
    gw_dlopen_quarantine();
    call->error = GW_E_QUARANTINED;
    call->result = (jvalue){0};
    snprintf(call->diagnostic, sizeof call->diagnostic,
             "Host signal router quarantined; discard process");
    return 1;
  }
#if defined(__ANDROID__) && defined(__aarch64__)
  if (gw_domain_borrowed() && current->guest_execute_direct) {
    uintptr_t prev_tp = gw_domain_borrowed_x18
                            ? gw_borrowed_platform_enter(
                                  &current->exchange.host, &borrowed_stack)
                            : 0;
    gw_arm64_callin_command(current, current->guest_execute_direct, call);
    if (gw_domain_borrowed_x18) {
      gw_borrowed_platform_leave(&borrowed_stack, prev_tp);
    }
    return 1;
  }
#endif
  struct exchange *e = &current->exchange;
  REQUIRE(!current->pending_call && !current->pending_rpc);
  current->pending_call = call;
  for (;;) {
    switch_to_guest(e);
    REQUIRE(!current->pending_call);
    struct fb_rpc *rpc = current->pending_rpc;
    if (!rpc) {
      break;
    }

    current->pending_rpc = NULL;
    if (current->pending_rpc_direct) {
      current->pending_rpc_direct = 0;
      fh_service_direct(host, rpc);
      continue;
    }
    fh_service(host, rpc);
  }
  return 1;
}
#endif

int gw_domain_command(struct host_context *host, struct fb_call *call,
                      int sequence) {
  if (reject_damaged_router(call, sequence)) {
    return 1;
  }
  if (!gw_domain_host_active()) {
    return 0;
  }
  struct exchange *e = &current->exchange;
#ifndef GW_DOMAIN_NONLOCAL
  REQUIRE(!current->pending_call && !current->pending_rpc);
  current->pending_call = call;
  for (;;) {
    switch_to_guest(e);
    REQUIRE(!current->pending_call);
    struct fb_rpc *rpc = current->pending_rpc;
    if (!rpc) {
      REQUIRE(atomic_load_explicit(&call->response, memory_order_acquire) ==
              sequence);
      break;
    }

    current->pending_rpc = NULL;
#if GW_DIRECT_HANDOFF
    if (current->pending_rpc_direct) {
      current->pending_rpc_direct = 0;
      fh_service_direct(host, rpc);
      continue;
    }
#endif
    fh_service(host, rpc);
  }
#else
  (void)host;
  while (atomic_load_explicit(&call->response, memory_order_acquire) !=
         sequence) {
    uint64_t host_mask = gw_nonlocal_mask_block();
    if (current->jump_resume) {
      REQUIRE(current->jump_record &&
              current->abort_checkpoint == current->jump_target);
      host_mask = current->jump_host_mask;
      current->jump_resume = 0;
    }
    e->host_execution_mask = host_mask;
    e->guest_execution_mask = signal_carrier_mask(current_signal, host_mask, 1);
    e->host_mask_valid = 1;
    gw_signal_stack_get(&e->host_altstack);
    current->executing_guest = 1;
    switch_to_guest(e);
    current->executing_guest = 0;
    gw_signal_stack_set(&e->host_altstack);
    signal_host_prune_notifications();
    if (current->jump_record) {
      route_guest_jump();
    }
    /* Guest RPCs may update guest_mask before yielding. The Host mask
     * belongs to this particular suspended Host frame, including when the
     * callback re-enters another native command. */
    host_mask = signal_host_physical_mask(signal_host_logical_mask(host_mask));
    gw_nonlocal_mask_restore(host_mask);
    if (reject_damaged_router(call, sequence)) {
      return 1;
    }
    full_host_poll();
  }
#endif
  return 1;
}

static void *stack_alloc(size_t size) {
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  char *p = mmap(NULL, size + 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS,
                 -1, 0);
  if (p == MAP_FAILED) {
    return NULL;
  }
  if (mprotect(p + page, size, PROT_READ | PROT_WRITE)) {
    munmap(p, size + 2 * page);
    return NULL;
  }
  return p + page;
}

static int wait_for_owner(_Atomic int *word, int wanted) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_MONOTONIC, &deadline)) {
    return errno;
  }
  deadline.tv_sec += 15;

  int observed;
  while ((observed = atomic_load_explicit(word, memory_order_acquire)) !=
         wanted) {
    int result =
        gw_host_futex_wait
            ? gw_host_futex_wait(word, (uint32_t)observed, &deadline)
            : syscall(SYS_futex, word, FUTEX_WAIT_BITSET | FUTEX_PRIVATE_FLAG,
                      observed, &deadline, NULL, FUTEX_BITSET_MATCH_ANY);
    if (result < 0 && errno != EINTR && errno != EAGAIN) {
      return atomic_load_explicit(word, memory_order_acquire) == wanted ? 0
                                                                        : errno;
    }
  }

  return 0;
}

static int owner_exchange(int operation) {
  int seq = gw_rpc_next_sequence(atomic_load(&session.request));
  session.operation = operation;
  atomic_store_explicit(&session.request, seq, memory_order_release);
  fb_event_notify(&fb_context_at(gw_host_bridge, 0)->guest_event);
  int error = 0;
  if (operation == JNI_DOMAIN_STOP || operation == JNI_DOMAIN_CHECK_STOP) {
    error = wait_for_owner(&session.response, seq);
  } else {
    int observed;
    while ((observed = atomic_load_explicit(&session.response,
                                            memory_order_acquire)) != seq) {
      wait_word(&session.response, observed);
    }
  }

  if (!error) {
    error = session.error;
    if (!error && operation == JNI_DOMAIN_STOP &&
        session.owner_stopped_mask != GW_DOMAIN_STOP_MASK) {
      error = EPROTO;
    }
  }
  return error;
}

int owner_command(struct jni_domain_context *context, int operation) {
  pthread_mutex_lock(&owner_lock);
  session.context = context;
  int error = owner_exchange(operation);
  pthread_mutex_unlock(&owner_lock);
  return error;
}

int gw_domain_owner_lookup(struct fb_call *lookup) {
  pthread_mutex_lock(&owner_lock);
  session.lookup = lookup;
  int error = owner_exchange(JNI_DOMAIN_LOOKUP);
  pthread_mutex_unlock(&owner_lock);
  return error;
}

int domain_owner_start(const char *loader, const char *libraries,
                       const char *service, int borrowed) {
  int lease_error = borrowed ? 0 : signal_router_lease_guest_nptl();
  if (lease_error) {
    return lease_error;
  }

  unsigned kind = borrowed ? GW_JNI_SERVICE_BORROWED : GW_JNI_SERVICE_ADOPTED;
#ifdef GW_DOMAIN_NONLOCAL
  if (!borrowed) {
    kind = GW_JNI_SERVICE_NATIVE_UNWIND;
  }
#endif
  uint64_t required = gw_jni_boot_capabilities(kind);
  if (!session.guest_notification) {
    required &= ~(GW_DOMAIN_CAP_WORKER_ASYNC | GW_DOMAIN_CAP_ADOPTED_ASYNC);
  }

  gw_jni_startup =
      (struct gw_jni_bootstrap){.magic = GW_JNI_BOOTSTRAP_MAGIC,
                                .version = GW_JNI_BOOTSTRAP_VERSION,
                                .size = sizeof gw_jni_startup,
                                .identity =
                                    {
#include "generated/bootstrap-identity.inc"
                                    },
                                .layout = gw_jni_transport_layout(),
                                .jni_version = gw_host_jni_version,
                                .required = required,
                                .session_address = (uintptr_t)&session};
#if GW_DIRECT_HANDOFF
  session.callout = borrowed ? &gw_host_callout_table : NULL;
#else
  session.callout = NULL;
#endif

  char pointer[32];
  snprintf(pointer, sizeof pointer, "%lx",
           (unsigned long)(uintptr_t)&gw_jni_startup);
  const char *arguments[] = {pointer};
  const struct gw_borrowed_owner_config launch = {.loader_path = loader,
                                                  .library_path = libraries,
                                                  .program_path = service,
                                                  .arguments = arguments,
                                                  .argument_count = 1};
  const struct gw_owner_note note = {.name = GW_DOMAIN_NOTE_OWNER,
                                     .type = GW_DOMAIN_NOTE_TYPE,
                                     .version = GW_JNI_BOOTSTRAP_VERSION};
  struct gw_owner_proof proof;
  int error =
      gw_owner_start_checked(&launch, &note, &session.owner_start_mask, &proof);
  if (error) {
    return error;
  }

  /* The pinned descriptor must remain valid while a late supervisor might
     still be opening it. Only the fixed startup reply proves consumption. */
  error = wait_for_owner(&gw_jni_startup.complete, 1);
  if (error) {
    return error;
  }
  gw_owner_release_proof(&proof);
  return gw_jni_boot_status(&gw_jni_startup);
}

/* Called only after fh_context has reserved its stable production slot. */
int gw_domain_context_start(struct host_context *host) {
  struct fb_context *w = fb_context_at(gw_host_bridge, host->id);
  int status = JNI_ENOMEM;
  int injected = atomic_exchange(&fail_next_context, 0);
  if (injected) {
    atomic_fetch_add(&expected_errors, 1);
  }
  struct jni_domain_context *c = calloc(1, sizeof *c);
  if (!c) {
    return JNI_ENOMEM;
  }
  REQUIRE(!current);
  current = c;
  c->id = host->id;
  c->fail_allocate = injected;
  c->borrowed_retirement = gw_loader_on_retirement_thread();
  struct exchange *e = &c->exchange;
  e->swap = domain_swap;
  e->host.saved[28] = (uintptr_t)host;
  e->host_tid = w->host_tid;
  e->host_tls = (uintptr_t)&host_tls;
  e->stack_low = (uintptr_t)stack_alloc(2 * 1024 * 1024);
  if (!e->stack_low) {
    goto fail;
  }
  e->stack_high = e->stack_low + 2 * 1024 * 1024;
#ifdef GW_DOMAIN_NONLOCAL
  c->abort_stack = (uintptr_t)stack_alloc(65536);
  c->guest_altstack.ss_flags = SS_DISABLE;
  if (!c->abort_stack) {
    goto fail;
  }
#endif
  if (gw_domain_call_begin(w)) {
    status = GW_DOMAIN_CONTEXT_BUSY;
    goto fail;
  }
  int borrowed = gw_domain_borrowed();
#if defined(__ANDROID__) && defined(__aarch64__)
  if (gw_domain_borrowed_x18 && gw_borrowed_platform_verify()) {
    gw_dlopen_quarantine();
    gw_domain_call_end();
    goto fail;
  }
  if (gw_domain_borrowed_x18 && gw_borrowed_platform_stack(&borrowed_stack)) {
    gw_domain_call_end();
    goto fail;
  }
#endif
  if (borrowed) {
    e->guest.tp = (uintptr_t)__builtin_thread_pointer();
  } else {
    current_signal = signal_acquire(e);
  }
  int allocated = (borrowed || current_signal)
                      ? owner_command(c, JNI_DOMAIN_ALLOC)
                      : ENOMEM;
  if (allocated) {
    gw_domain_call_end();
    if (borrowed && c->borrowed.storage) {
      gw_dlopen_quarantine();
      return JNI_ERR;
    }
    if (borrowed && allocated != ENOMEM && allocated != ENOSPC) {
      status = JNI_ERR;
    }
    goto fail;
  }
  gw_domain_seed(&e->guest, (uintptr_t)domain_start, (uintptr_t)c,
                 (uintptr_t)session.entry, borrowed);
#ifdef GW_DOMAIN_NONLOCAL
  uint64_t host_mask = gw_nonlocal_mask_block();
  c->guest_mask = host_mask;
  e->host_execution_mask = host_mask;
  e->guest_execution_mask = signal_carrier_mask(current_signal, host_mask, 1);
  e->host_mask_valid = 1;
  gw_signal_stack_get(&e->host_altstack);
#endif
  switch_to_guest(e);
  gw_domain_call_end();
  int ready = atomic_load_explicit(&c->ready, memory_order_acquire);
#ifdef GW_DOMAIN_NONLOCAL
  gw_signal_stack_set(&e->host_altstack);
  if (ready > 0 && session.guest_notification) {
    REQUIRE(!signal_guest_carrier_attach(current_signal));
    e->guest_execution_mask = signal_carrier_mask(current_signal, host_mask, 1);
    host_mask = signal_host_physical_mask(signal_host_logical_mask(host_mask));
  }
  gw_nonlocal_mask_restore(host_mask);
#endif
  if (ready < 0 || (borrowed && c->borrowed_stop_error)) {
    if (ready < 0) {
      fprintf(stderr, "Guest carrier diagnostic binding failed (%d)\n", -ready);
    }
    gw_dlopen_quarantine();
    return JNI_ERR;
  }
  REQUIRE(ready > 0);
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
  _Static_assert(sizeof(_Atomic uint8_t) == sizeof(uint8_t) &&
                     sizeof(_Atomic int) == sizeof(int) &&
                     sizeof(_Atomic uintptr_t) == sizeof(uintptr_t),
                 "atomic flag pointer ABI");
  gw_carrier_tls.host = host;
  gw_carrier_tls.domain = c;
  gw_carrier_tls.borrowed_stack = &borrowed_stack;
  gw_carrier_tls.borrowed_carrier = &borrowed_carrier;
  gw_carrier_tls.quarantined =
      (const _Atomic uint8_t *)gw_dlopen_quarantined_ptr();
  gw_carrier_tls.router_error = (const _Atomic int *)signal_router_error_ptr();
  gw_carrier_tls.platform_error =
      gw_domain_borrowed_x18
          ? (const _Atomic int *)gw_borrowed_platform_error_ptr()
          : NULL;
  gw_carrier_tls.platform_tp_slot =
      gw_domain_borrowed_x18
          ? (_Atomic uintptr_t *)gw_borrowed_platform_tp_slot(&c->exchange.host,
                                                              &borrowed_stack)
          : NULL;
  gw_carrier_tls.admission = gw_domain_borrowed() ? &borrowed_admission : NULL;
#endif
  atomic_fetch_add(&domains_created, 1);
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
  if (borrowed && gw_active_env_router) {
    /* GNU setup has yielded. No library has observed its environment yet. */
    JNIEnv functions = *host->env;
    if (gw_vm_handles) {
      /* ARM64 domain_swap saves registers through saved[22]. Keep the
       * carrier's environment and live table address beside FPCR/FPSR.
       * Never cache individual JNI targets across a JVMTI table update. */
      e->host.saved[23] = (uintptr_t)host->env;
      e->host.saved[24] = (uintptr_t)functions;
      c->vm_callout = gw_host_vm_callout;
      c->vm_active_context = c;
    }
    size_t slots = gw_jni_routed_slots(gw_host_jni_version);
    int rc = gw_active_slot_router
                 ? gw_active_slot_router(host->env, e->stack_low, e->stack_high,
                                         c->guest_env, slots,
                                         &c->vm_active_context, gw_active_vm_slots)
                 : gw_active_env_router(host->env, e->stack_low, e->stack_high,
                                        c->guest_env, slots);
    if (rc) {
      c->vm_active_context = NULL;
      c->vm_callout = NULL;
      if (gw_domain_context_stop(host, 0)) gw_dlopen_quarantine();
      return JNI_ERR;
    }
    host->host_functions = functions;
    host->guest_module = c->guest_module;
    /* The route and both TLS addresses belong to this OS thread. */
    host->host_errno = &errno;
    c->guest_env = host->env;
  }
#endif
  return JNI_OK;
fail:
#if defined(__ANDROID__) && defined(__aarch64__)
  gw_borrowed_platform_release(&borrowed_stack);
#endif
  if (current_signal) {
    signal_release(current_signal);
  }
  current_signal = NULL;
  if (c->abort_stack) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    munmap((void *)(c->abort_stack - page), 65536 + 2 * page);
  }
  if (e->stack_low) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    munmap((void *)(e->stack_low - page), 2 * 1024 * 1024 + 2 * page);
  }
  free(c);
  current = NULL;
  return status;
}

int gw_domain_context_stop(struct host_context *host, int thread_exiting) {
  if (!current) {
    return EINVAL;
  }
  struct jni_domain_context *c = current;
  REQUIRE(c->id == host->id);
  if (c->live_signals || c->abort_checkpoint || c->host_rpc || c->jump_record ||
      c->host_guard || c->jump_resume || c->guest_rpc_owner ||
      c->abort_resume) {
    return EBUSY;
  }
  int error;
  if (gw_domain_borrowed()) {
    struct fb_context *w = fb_context_at(gw_host_bridge, host->id);
    error = borrowed_begin(GW_BORROWED_READ, thread_exiting, w);
  } else {
    error = signal_prepare_release(current_signal, thread_exiting);
  }
  if (error) {
    return error;
  }
  atomic_store(&c->stop, 1);
#ifdef GW_DOMAIN_NONLOCAL
  uint64_t host_mask = gw_nonlocal_mask_block();
  gw_signal_stack_get(&c->exchange.host_altstack);
#endif
  switch_to_guest(&c->exchange);
#ifdef GW_DOMAIN_NONLOCAL
  gw_signal_stack_set(&c->exchange.host_altstack);
  if (session.guest_notification) {
    REQUIRE(!signal_guest_carrier_detach(current_signal));
    host_mask = signal_host_physical_mask(signal_host_logical_mask(host_mask));
  }
  gw_nonlocal_mask_restore(host_mask);
#endif
  REQUIRE(c->exchange.state == DOMAIN_DONE);
  if (gw_domain_borrowed() && c->borrowed_stop_error) {
    fprintf(stderr, "Borrowed JNI carrier detach failed (%d)\n",
            c->borrowed_stop_error);
    gw_dlopen_quarantine();
    gw_domain_call_end();
    return EIO;
  }
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
  /* A pthread destructor can run after its JavaThread has already gone.
   * Explicit detach runs while the environment is still valid. */
  if (!thread_exiting && gw_active_env_router && c->guest_env == host->env) {
    int rc = gw_active_slot_router
                 ? gw_active_slot_router(host->env, 0, 0, NULL, 0, NULL, NULL)
                 : gw_active_env_router(host->env, 0, 0, NULL, 0);
    if (rc) {
      gw_dlopen_quarantine();
      gw_domain_call_end();
      return EIO;
    }
  }
#endif
  error = owner_command(c, JNI_DOMAIN_FREE);
  if (error && gw_domain_borrowed()) {
    fprintf(stderr, "Borrowed JNI carrier release failed (%d)\n", error);
    gw_dlopen_quarantine();
    gw_domain_call_end();
    return EIO;
  }
  REQUIRE(!error);
#if defined(__ANDROID__) && defined(__aarch64__)
  gw_borrowed_platform_release(&borrowed_stack);
#endif
  if (current_signal) {
    signal_release(current_signal);
  }
  gw_domain_call_end();
  current_signal = NULL;
  size_t page = (size_t)sysconf(_SC_PAGESIZE);
  if (c->abort_stack) {
    REQUIRE(!munmap((void *)(c->abort_stack - page), 65536 + 2 * page));
  }
  REQUIRE(!munmap((void *)(c->exchange.stack_low - page),
                  2 * 1024 * 1024 + 2 * page));
  free(c);
  current = NULL;
#if GW_DIRECT_HANDOFF && defined(__ANDROID__) && defined(__aarch64__)
  host->host_functions = NULL;
  host->guest_module = NULL;
  host->host_errno = NULL;
  gw_carrier_tls.host = NULL;
  gw_carrier_tls.domain = NULL;
  gw_carrier_tls.platform_tp_slot = NULL;
#endif
  atomic_fetch_add(&domains_finished, 1);
  return 0;
}
