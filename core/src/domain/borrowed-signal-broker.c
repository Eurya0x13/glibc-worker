#define _GNU_SOURCE
#include "borrowed-signal-broker.h"
#include "borrowed-signal-frame.h"
#include "guest-signal-dispatch.h"
#include "guest-signal-io.h"
#include "guest-fd-lease.h"
#include "guest-fd-state.h"
#include "guest-epoll.h"
#include "guest-signalfd.h"
#include "job-control.h"
#include "signal-user-copy.h"
#include "nonlocal-mask.h"
#include "signal-stack.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/resource.h>

#define SIGNAL_BIT(number) (UINT64_C(1) << ((number) - 1))

static const uint64_t native_faults = SIGNAL_BIT(SIGSEGV) | SIGNAL_BIT(SIGBUS) |
                                      SIGNAL_BIT(SIGILL) | SIGNAL_BIT(SIGFPE) |
                                      SIGNAL_BIT(SIGTRAP) | SIGNAL_BIT(SIGSYS);
static const uint64_t private_signals =
    (UINT64_C(3) << 31) | (UINT64_C(3) << 62) | SIGNAL_BIT(SIGKILL) |
    SIGNAL_BIT(SIGSTOP);

/* Native VM fault dispositions and the leased RT transport stay private.
 * Job control keeps a single kernel disposition for this process. */
static uint64_t application_signals, virtual_mask, worker_kernel_mask;
static int notification_number;
static int (*unbind_mask)(void);
static const int binding_active = 1;

static struct gw_signal_targets targets;
static struct sigaction previous;
static _Atomic uintptr_t worker_tp;
static _Atomic int admitted;
static _Atomic int failure;
static int (*bind_mask)(uint64_t *, const uint64_t *, const int *, uint64_t);
static _Thread_local struct gw_signal_target *current;
static _Thread_local uint64_t logical;
static _Thread_local int restoring_transport;

/* Published once for the admitted bionic carrier. The GNU owner owns the
 * target and stack until the carrier has blocked and drained notifications. */
static struct {
  _Atomic uintptr_t tp;
  uint64_t logical;
  struct gw_borrowed_signal_endpoint endpoint;
  struct gw_signal_target *target;
  struct gw_signal_stack_storage alt;
  ucontext_t async_frame;
  volatile sig_atomic_t async_active;
  struct gw_guest_fd_lease *loans;
} borrowed;

static int on_borrowed(void) {
  return atomic_load_explicit(&borrowed.tp, memory_order_acquire) ==
         (uintptr_t)__builtin_thread_pointer();
}

static struct gw_signal_target *guest_recipient(void) {
  if (on_borrowed()) {
    return borrowed.target;
  }
  return atomic_load_explicit(&worker_tp, memory_order_acquire) ==
                 (uintptr_t)__builtin_thread_pointer()
             ? current
             : NULL;
}

struct gw_guest_fd_lease **gw_borrowed_fd_lease_slot(void) {
  return on_borrowed() ? &borrowed.loans : NULL;
}

const void *gw_guest_fd_scope(void) {
  return on_borrowed() && borrowed.async_active ? &borrowed.async_frame : NULL;
}

/* Shared delivery code reports committed wake failures through this hook.
 * Keep the first error until the owner tears down the broker. */
void gw_guest_workers_wake_error(int error) {
  if (error) {
    int clean = 0;
    atomic_compare_exchange_strong(&failure, &clean, error);
  }
}

static int notify(void *unused, struct gw_signal_target *target) {
  (void)unused;
  pid_t pid = getpid();
  siginfo_t packet = {.si_signo = notification_number, .si_code = SI_QUEUE};
  packet.si_pid = pid;
  packet.si_uid = getuid();
  packet.si_value.sival_ptr = &targets;
  return syscall(SYS_rt_tgsigqueueinfo, pid, target->tid, notification_number,
                 &packet)
             ? errno
             : 0;
}

static void deliver(struct gw_guest_signal_state state, void *frame) {
  int saved = errno;
  struct gw_signal_delivery delivery;
  int selected;
  while ((selected = gw_signal_actions_deliver(&gw_guest_actions, state.target,
                                               &delivery)) > 0) {
    if (state.target == borrowed.target && borrowed.endpoint.accept &&
        !borrowed.endpoint.accept(borrowed.endpoint.context, &delivery)) {
      return;
    }
    errno = saved;
    gw_guest_signal_deliver(&delivery, frame, state);
    saved = errno;
  }
  errno = saved;
  if (selected < 0) {
    gw_guest_workers_wake_error(-selected);
  }
}

int gw_borrowed_signal_check_context(enum gw_context_operation operation,
                                     ucontext_t *saved,
                                     const ucontext_t *target,
                                     const uint64_t *entry_mask) {
  (void)saved;
  (void)entry_mask;
  if ((operation == GW_CONTEXT_RESTORE || operation == GW_CONTEXT_SWAP) &&
      (uintptr_t)__builtin_thread_pointer() ==
          atomic_load_explicit(&borrowed.tp, memory_order_acquire) &&
      borrowed.async_active &&
      (!target || !gw_stack_contains(&borrowed.alt.stack,
                                     gw_signal_interrupted_sp(target)))) {
    return EXDEV;
  }
  return 0;
}

int gw_borrowed_signal_in_handler(void) {
  return borrowed.async_active;
}

static int dispatch_borrowed(int number, void *information, ucontext_t *frame) {
  const struct gw_borrowed_signal_endpoint *p = &borrowed.endpoint;
  int error = p->enter(p->token, p->ticket);
  if (error) {
    return error;
  }

  /* Synchronous repairs can edit the original frame. Asynchronous Guest
   * callbacks may inspect the interruption without editing Host registers. */
  stack_t host_stack = frame->uc_stack;
  sigset_t host_mask = frame->uc_sigmask;
  frame->uc_stack = borrowed.alt.stack;
  struct gw_guest_signal_state state = {.logical = &borrowed.logical,
                                        .carrier = UINT64_MAX,
                                        .virtual_mask = UINT64_MAX,
                                        .target = borrowed.target};
  if (number) {
    error = gw_guest_signal_dispatch(number, information, frame, state);
  } else {
    gw_borrowed_signal_snapshot(&borrowed.async_frame, frame);
    borrowed.async_active = 1;
    deliver(state, &borrowed.async_frame);
    borrowed.async_active = 0;
  }
  frame->uc_stack = host_stack;
  frame->uc_sigmask = host_mask;

  int leave_error = p->leave(p->token, p->ticket);
  return error ? error : leave_error;
}

int gw_borrowed_signal_fault_dispatch(int number, void *information,
                                      void *frame) {
  return dispatch_borrowed(number, information, frame);
}

/* Match physical TP before reaching native worker TLS or the admitted
 * carrier's published state. Foreign threads never enter Guest code. */
__attribute__((no_stack_protector)) static void receive(int number,
                                                        siginfo_t *packet,
                                                        void *frame) {
  uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
  if (!tp || number != notification_number || packet->si_code != SI_QUEUE ||
      packet->si_value.sival_ptr != &targets) {
    return;
  }
  if (atomic_load_explicit(&borrowed.tp, memory_order_acquire) == tp) {
    if (packet->si_pid == getpid()) {
      if (borrowed.endpoint.interrupt) {
        borrowed.endpoint.interrupt(borrowed.endpoint.context, frame);
      }
      gw_signal_target_poll_notify(borrowed.target);
      int error = dispatch_borrowed(0, NULL, frame);
      if (error) {
        gw_guest_workers_wake_error(error);
        if (borrowed.endpoint.failed) {
          borrowed.endpoint.failed(borrowed.endpoint.context, error);
        }
      }
    }
    return;
  }
  if (atomic_load_explicit(&worker_tp, memory_order_acquire) != tp ||
      !current || packet->si_pid != getpid()) {
    return;
  }

  struct gw_guest_signal_state state = {.logical = &logical,
                                        .carrier = worker_kernel_mask,
                                        .virtual_mask = virtual_mask,
                                        .target = current};
  gw_signal_target_poll_notify(current);
  deliver(state, frame);
}

static void mask_changed(uint64_t mask) {
  struct gw_signal_target *target = guest_recipient();
  if (target) {
    struct gw_signal_publication result = gw_signal_target_mask(target, mask);
    gw_guest_workers_wake_error(result.status ? result.status
                                              : result.wake_error);
  }
}

static int send_signal(void *thread, int tid, const siginfo_t *packet,
                       int *handled) {
  *handled = 1;
  int number = packet->si_signo;
  if (number < 0 || number > 64 ||
      (number && !(application_signals & SIGNAL_BIT(number)))) {
    return ENOTSUP;
  }
  struct gw_signal_publication result =
      gw_signal_actions_send(&gw_guest_actions, (uintptr_t)thread, tid, packet);
  gw_guest_workers_wake_error(result.wake_error);
  return result.status;
}

static int change_action(int number, const void *input, void *output,
                         int *handled) {
  if (number == 63 || number == 64 ||
      (number == notification_number && restoring_transport) ||
      (number > 0 && number <= 64 &&
       (GW_JOB_CONTROL_MASK & SIGNAL_BIT(number)))) {
    *handled = 0; /* NPTL installs its own internal handlers. */
    return 0;
  }
  *handled = 1;
  if (number <= 0 || number > 64 ||
      !(application_signals & SIGNAL_BIT(number))) {
    errno = EBUSY;
    return -1;
  }
  return gw_guest_sigaction(number, input, output, handled);
}

int gw_borrowed_signals_start(int notification, uint64_t legacy_signals) {
  if (notification < SIGRTMIN || notification > SIGRTMAX ||
      (private_signals & SIGNAL_BIT(notification))) {
    return EINVAL;
  }
  notification_number = notification;

  int (*action)(int (*)(int, const void *, void *, int *)) =
      dlsym(RTLD_DEFAULT, "__gw_domain_sigaction_hook");
  int (*send)(unsigned, int (*)(void *, int, const siginfo_t *, int *)) =
      dlsym(RTLD_DEFAULT, "__gw_domain_signal_send_hook");
  int (*mask)(unsigned, void (*)(uint64_t)) =
      dlsym(RTLD_DEFAULT, "__gw_domain_mask_hook");
  bind_mask = dlsym(RTLD_DEFAULT, "__gw_domain_mask_bind");
  unbind_mask = dlsym(RTLD_DEFAULT, "__gw_trial_mask_unbind");
  gw_kernel_syscall native = dlsym(RTLD_DEFAULT, "__gw_domain_kernel_syscall");
  if (!action || !send || !mask || !bind_mask || !native) {
    return ENOSYS;
  }
  gw_guest_kernel_call = native;
  application_signals =
      unbind_mask ? ~(private_signals | native_faults | GW_JOB_CONTROL_MASK |
                      SIGNAL_BIT(notification_number))
                  : legacy_signals;
  virtual_mask = application_signals | SIGNAL_BIT(notification_number);
  if (unbind_mask) {
    virtual_mask = ~(SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(SIGSTOP) |
                     (UINT64_C(3) << 62) | GW_JOB_CONTROL_MASK);
  }
  worker_kernel_mask = virtual_mask & ~SIGNAL_BIT(notification_number);

  int error = gw_signal_user_copy_prepare();
  if (error) {
    return error;
  }
  if (sigaction(notification_number, NULL, &previous)) {
    return errno;
  }
  if (previous.sa_handler != SIG_DFL) {
    return EBUSY;
  }
  struct rlimit limit;
  if (getrlimit(RLIMIT_SIGPENDING, &limit)) {
    return errno;
  }

  struct sigaction transport = {
      .sa_sigaction = receive,
      .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
  sigfillset(&transport.sa_mask);
  if (sigaction(notification_number, &transport, NULL)) {
    return errno;
  }
  gw_signal_targets_init(&targets, ~application_signals, limit.rlim_cur, notify,
                         NULL);
  gw_guest_signals_init(&targets, ~application_signals);
  gw_guest_fds_publish(&targets);
  error = gw_signal_targets_enable_waits(&targets);
  if (!error) {
    error = mask(1, mask_changed);
  }
  if (error) {
    return sigaction(notification_number, &previous, NULL) ? EOWNERDEAD : error;
  }

  /* These hooks remain installed for this GNU runtime's lifetime. */
  error = send(1, send_signal);
  if (!error) {
    error = action(change_action);
  }
  if (!error && unbind_mask) {
    error = gw_guest_signal_io_install(guest_recipient);
  }
  if (error) {
    gw_guest_workers_wake_error(error);
    return EOWNERDEAD;
  }
  return 0;
}

int gw_borrowed_signals_stop(void) {
  /* Only the owner reaches this after joining the admitted GNU worker.
   * Keep the GNU hooks and their storage for the GNU runtime lifetime. */
  uint64_t mask = gw_nonlocal_mask_block();
  int error = gw_guest_signalfd_stop();
  if (!error) {
    gw_guest_fds_lock();
    error = gw_guest_epoll_stop();
    gw_guest_fds_unlock();
  }
  if (error) {
    gw_nonlocal_mask_restore(mask);
    return error;
  }

  gw_signal_actions_close(&gw_guest_actions);
  gw_signal_targets_close(&targets);
  error = gw_signal_targets_destroy(&targets);
  gw_nonlocal_mask_restore(mask);

  /* Only the joining owner can query and restore the private transport.
   * Preserve any foreign registration that has replaced the leased action. */
  restoring_transport = 1;
  struct sigaction active;
  int restore_error = 0;
  if (sigaction(notification_number, NULL, &active)) {
    restore_error = errno;
  } else if (!(active.sa_flags & SA_SIGINFO) ||
             active.sa_sigaction != receive) {
    restore_error = EBUSY;
  } else if (sigaction(notification_number, &previous, NULL)) {
    restore_error = errno;
  }
  restoring_transport = 0;

  gw_guest_workers_wake_error(error ? error : restore_error);
  return atomic_load(&failure);
}

int gw_borrowed_worker_signal_prepare(void *key, uint64_t inherited,
                                      struct gw_signal_target **target) {
  int empty = 0;
  if (!atomic_compare_exchange_strong(&admitted, &empty, 1)) {
    return EBUSY;
  }

  int error = gw_signal_target_prepare(&targets, (uintptr_t)key, inherited,
                                       NULL, target);
  if (!error) {
    error = gw_signal_target_retain(*target);
    if (error) {
      gw_signal_target_close(*target);
      gw_signal_target_retire(*target);
    }
  }
  if (error) {
    atomic_store(&admitted, 0);
  }
  return error;
}

void gw_borrowed_worker_signal_complete(struct gw_signal_target *target,
                                        int error) {
  if (error) {
    gw_signal_target_close(target);
    gw_guest_workers_wake_error(gw_signal_target_retire(target));
    atomic_store(&admitted, 0);
  }
  gw_guest_workers_wake_error(gw_signal_target_retire(target));
}

void gw_borrowed_worker_signal_enter(struct gw_signal_target *target) {
  current = target;
  logical = target->receiver.blocked;
  /* The hook executes before NPTL unblocks the kernel mask. Only the
   * admitted worker may receive notifications or use this GNU signal entry. */
  if (bind_mask(&logical, &worker_kernel_mask, &binding_active, virtual_mask) ||
      gw_signal_target_activate(target, gettid())) {
    _exit(126);
  }
  int representative =
      gw_signal_actions_representative(&gw_guest_actions, target);
  if (representative && representative != EALREADY) {
    _exit(126);
  }
  atomic_store(&worker_tp, (uintptr_t)__builtin_thread_pointer());
}

void gw_borrowed_worker_signal_leave(struct gw_signal_target *target) {
  gw_guest_fd_lease_finish(target);
  atomic_store(&worker_tp, 0);
  current = NULL;
  if (!atomic_load_explicit(&borrowed.tp, memory_order_acquire)) {
    /* The standalone worker is the last receiver. Drop the representative
     * pin before its lifecycle pin is retired. */
    gw_signal_actions_close(&gw_guest_actions);
  }
  gw_signal_target_close(target);
  gw_guest_workers_wake_error(gw_signal_target_retire(target));
  atomic_store(&admitted, 0);
}

int gw_borrowed_signal_bind(void) {
  if (!on_borrowed()) {
    return ESRCH;
  }
  return bind_mask(&borrowed.logical, &worker_kernel_mask, &binding_active,
                   virtual_mask);
}

int gw_borrowed_signal_unbind(void) {
  if (!on_borrowed()) {
    return ESRCH;
  }
  if (borrowed.loans) {
    return EBUSY;
  }
  return unbind_mask ? unbind_mask() : ENOTSUP;
}

const stack_t *gw_borrowed_signal_stack(void) {
  return &borrowed.alt.stack;
}

struct gw_signal_target *gw_borrowed_signal_target(void) {
  return borrowed.target;
}

int gw_borrowed_signal_has_mask_binding(void) {
  return unbind_mask != NULL;
}

int gw_borrowed_signal_open(const struct gw_borrowed_signal_endpoint *endpoint,
                            int notification, uint64_t legacy_signals) {
  int error = gw_signal_stack_allocate(&borrowed.alt);
  if (error) {
    return error;
  }
  error = gw_borrowed_signals_start(notification, legacy_signals);
  if (error) {
    if (error != EOWNERDEAD) {
      gw_signal_stack_release(&borrowed.alt);
    }
    return error;
  }

  uint64_t kernel = gw_nonlocal_mask_block();
  error = gw_signal_target_open(&targets, (uintptr_t)endpoint->token,
                                endpoint->tid, 0, NULL, &borrowed.target);
  if (!error) {
    error =
        gw_signal_actions_representative(&gw_guest_actions, borrowed.target);
  }
  if (!error) {
    borrowed.endpoint = *endpoint;
    borrowed.logical = 0;
    atomic_store_explicit(&borrowed.tp, endpoint->physical,
                          memory_order_release);
  }
  gw_nonlocal_mask_restore(kernel);
  if (error && gw_borrowed_signal_close()) {
    return EOWNERDEAD;
  }
  return error;
}

int gw_borrowed_signal_close(void) {
  uint64_t kernel = gw_nonlocal_mask_block();
  atomic_store_explicit(&borrowed.tp, 0, memory_order_release);
  gw_signal_actions_close(&gw_guest_actions);
  if (borrowed.target) {
    gw_signal_target_close(borrowed.target);
    gw_guest_workers_wake_error(gw_signal_target_release(borrowed.target));
    borrowed.target = NULL;
  }
  gw_nonlocal_mask_restore(kernel);

  int error = gw_borrowed_signals_stop();
  return error ? error : gw_signal_stack_release(&borrowed.alt);
}

int gw_borrowed_signal_fault_open(
    const struct gw_borrowed_signal_endpoint *endpoint, int number,
    const struct sigaction *action) {
  int error = gw_signal_stack_allocate(&borrowed.alt);
  if (error) {
    return error;
  }

  borrowed.endpoint = *endpoint;
  borrowed.logical = 0;
  uint64_t mask = gw_nonlocal_mask_block();
  gw_guest_signals_init(NULL, 0);
  error = gw_signal_actions_change(&gw_guest_actions, number, action, NULL);
  gw_nonlocal_mask_restore(mask);
  if (error) {
    gw_signal_stack_release(&borrowed.alt);
  }
  return error;
}

int gw_borrowed_signal_fault_close(void) {
  uint64_t mask = gw_nonlocal_mask_block();
  gw_signal_actions_close(&gw_guest_actions);
  gw_nonlocal_mask_restore(mask);
  return gw_signal_stack_release(&borrowed.alt);
}
