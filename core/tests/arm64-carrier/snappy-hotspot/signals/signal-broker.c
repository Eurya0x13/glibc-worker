#define _GNU_SOURCE
#include "signal-broker.h"
#include "carrier-signal-io.h"
#include "../../snappy-art/session.h"
#include "context-events.h"
#include "guest-signal-dispatch.h"
#include "guest-signal-io.h"
#include "guest-fd-lease.h"
#include "guest-fd-state.h"
#include "guest-epoll.h"
#include "guest-signalfd.h"
#include "job-control.h"
#include "signal-user-copy.h"
#include "host-wait-probe.h"
#include "nonlocal-mask.h"
#include "../recovery/owner-recovery.h"
#include "signal-stack.h"
#include "borrowed-signal-frame.h"
#include <dlfcn.h>
#include <errno.h>
#include <linux/audit.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>

/* The disposable ART/HotSpot fixture leases one unused kernel RT number
 * for notifications. Guest application signums stay in the logical queue. */
enum { NOTIFICATION = WORKER_NOTIFICATION };

#define SIGNAL_BIT(number) (UINT64_C(1) << ((number) - 1))

static const uint64_t probe_signals =
    SIGNAL_BIT(SIGWINCH) | SIGNAL_BIT(SIGUSR1) | SIGNAL_BIT(SIGUSR2) |
    SIGNAL_BIT(CARRIER_QUEUED_SIGNAL);
static const uint64_t native_faults = SIGNAL_BIT(SIGSEGV) | SIGNAL_BIT(SIGBUS) |
                                      SIGNAL_BIT(SIGILL) | SIGNAL_BIT(SIGFPE) |
                                      SIGNAL_BIT(SIGTRAP) | SIGNAL_BIT(SIGSYS);
static const uint64_t private_signals =
    (UINT64_C(3) << 31) | (UINT64_C(3) << 62) | SIGNAL_BIT(SIGKILL) |
    SIGNAL_BIT(SIGSTOP) | SIGNAL_BIT(NOTIFICATION);

/* Native VM fault dispositions and the leased RT transport stay private.
 * Job control keeps a single kernel disposition for this process. */
static uint64_t application_signals, virtual_mask, worker_kernel_mask;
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

/* Published once for the controlled bionic carrier. The GNU owner owns the
 * target and stack until the carrier has blocked and drained notifications. */
static struct {
  _Atomic uintptr_t tp;
  uint64_t logical;
  struct session *session;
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
  siginfo_t packet = {.si_signo = NOTIFICATION, .si_code = SI_QUEUE};
  packet.si_pid = pid;
  packet.si_uid = getuid();
  packet.si_value.sival_ptr = &targets;
  return syscall(SYS_rt_tgsigqueueinfo, pid, target->tid, NOTIFICATION, &packet)
             ? errno
             : 0;
}

static void deliver(struct gw_guest_signal_state state, void *frame) {
  int saved = errno;
  struct gw_signal_delivery delivery;
  int selected;
  while ((selected = gw_signal_actions_deliver(&gw_guest_actions, state.target,
                                               &delivery)) > 0) {
    if (state.target == borrowed.target &&
        borrowed.session->carrier_signal.process_batch &&
        delivery.source != GW_SIGNAL_PROCESS) {
      atomic_store(&borrowed.session->carrier_signal.phase, CARRIER_FAILED);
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

static int check_guest_context(enum gw_context_operation operation,
                               ucontext_t *saved, const ucontext_t *target,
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

static int in_borrowed_handler(void) {
  return borrowed.async_active;
}

static int dispatch_borrowed(int number, void *information, ucontext_t *frame) {
  struct session *p = borrowed.session;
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
    gw_arm64_signal_snapshot(&borrowed.async_frame, frame);
    borrowed.async_active = 1;
    deliver(state, &borrowed.async_frame);
    borrowed.async_active = 0;
  }
  frame->uc_stack = host_stack;
  frame->uc_sigmask = host_mask;

  int leave_error = p->leave(p->token, p->ticket);
  return error ? error : leave_error;
}

static int dispatch_fault(int number, void *information, void *frame) {
  return dispatch_borrowed(number, information, frame);
}

/* Match physical TP before reaching native worker TLS or the admitted
 * carrier's published state. Foreign threads never enter Guest code. */
__attribute__((no_stack_protector)) static void receive(int number,
                                                        siginfo_t *packet,
                                                        void *frame) {
  uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
  if (!tp || number != NOTIFICATION || packet->si_code != SI_QUEUE ||
      packet->si_value.sival_ptr != &targets) {
    return;
  }
  if (atomic_load_explicit(&borrowed.tp, memory_order_acquire) == tp) {
    if (packet->si_pid == getpid()) {
      struct carrier_signal_sample *sample = &borrowed.session->carrier_signal;
      if (sample->hide_host_wait) {
        atomic_fetch_add(&sample->wait_hidden, sample->hide_host_wait(frame));
      }
      gw_signal_target_poll_notify(borrowed.target);
      int error = dispatch_borrowed(0, NULL, frame);
      if (error) {
        gw_guest_workers_wake_error(error);
        atomic_store(&borrowed.session->carrier_signal.phase, CARRIER_FAILED);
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
      (number == NOTIFICATION && restoring_transport) ||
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

int embedded_signals_start(void) {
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
      unbind_mask ? ~(private_signals | native_faults | GW_JOB_CONTROL_MASK)
                  : probe_signals;
  virtual_mask = application_signals | SIGNAL_BIT(NOTIFICATION);
  if (unbind_mask) {
    virtual_mask = ~(SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(SIGSTOP) |
                     (UINT64_C(3) << 62) | GW_JOB_CONTROL_MASK);
  }
  worker_kernel_mask = virtual_mask & ~SIGNAL_BIT(NOTIFICATION);

  int error = gw_signal_user_copy_prepare();
  if (error) {
    return error;
  }
  if (sigaction(NOTIFICATION, NULL, &previous)) {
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
  if (sigaction(NOTIFICATION, &transport, NULL)) {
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
    return sigaction(NOTIFICATION, &previous, NULL) ? EOWNERDEAD : error;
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

int embedded_signals_stop(void) {
  /* Only the owner reaches this after joining the admitted GNU worker.
   * Keep the GNU hooks and their storage for the fixture process lifetime. */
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
  if (sigaction(NOTIFICATION, NULL, &active)) {
    restore_error = errno;
  } else if (!(active.sa_flags & SA_SIGINFO) ||
             active.sa_sigaction != receive) {
    restore_error = EBUSY;
  } else if (sigaction(NOTIFICATION, &previous, NULL)) {
    restore_error = errno;
  }
  restoring_transport = 0;

  gw_guest_workers_wake_error(error ? error : restore_error);
  return atomic_load(&failure);
}

int embedded_signal_prepare(void *key, uint64_t inherited,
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

void embedded_signal_complete(struct gw_signal_target *target, int error) {
  if (error) {
    gw_signal_target_close(target);
    gw_guest_workers_wake_error(gw_signal_target_retire(target));
    atomic_store(&admitted, 0);
  }
  gw_guest_workers_wake_error(gw_signal_target_retire(target));
}

void embedded_signal_enter(struct gw_signal_target *target) {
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

void embedded_signal_leave(struct gw_signal_target *target) {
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

static int resume_native_handler(int number) {
  if (number == SIGUSR1) {
    sigjmp_buf checkpoint;
    int reason = sigsetjmp(checkpoint, 1);
    if (!reason) {
      siglongjmp(checkpoint, 41);
    }
    return reason == 41;
  }
  if (number == SIGUSR2) {
    ucontext_t checkpoint;
    volatile sig_atomic_t restored = 0;
    if (getcontext(&checkpoint)) {
      return 0;
    }
    if (!restored) {
      restored = 1;
      setcontext(&checkpoint);
      return 0;
    }
    return restored == 1;
  }
  return 0;
}

static void process_signal(struct session *p, int number,
                           const siginfo_t *packet) {
  struct carrier_signal_sample *sample = &p->carrier_signal;
  unsigned index = atomic_load(&sample->process_delivered);
  int queued = index != 0;
  int expected = queued ? CARRIER_QUEUED_SIGNAL : SIGWINCH;
  if (index >= 4 || number != expected || packet->si_signo != expected ||
      packet->si_code != (queued ? SI_QUEUE : SI_USER) ||
      (queued && packet->si_value.sival_int != 4200 + (int)index) ||
      packet->si_pid != getpid() || packet->si_uid != getuid() ||
      gettid() != p->tid || pthread_self() != (pthread_t)p->token ||
      (uintptr_t)__builtin_thread_pointer() != p->physical ||
      !gw_stack_contains(&borrowed.alt.stack, (uintptr_t)&index)) {
    atomic_store(&sample->phase, CARRIER_FAILED);
    return;
  }

  atomic_fetch_add(&sample->process_delivered, 1);
  if (index == 3) {
    int armed = CARRIER_ARMED;
    atomic_compare_exchange_strong(&sample->phase, &armed, CARRIER_DELIVERED);
  }
}

static void borrowed_signal(int number, siginfo_t *packet, void *frame) {
  struct session *p = borrowed.session;
  struct carrier_signal_sample *sample = &p->carrier_signal;
  if (sample->process_batch) {
    process_signal(p, number, packet);
    return;
  }
  int *cell = p->guest_errno();
  uintptr_t pc = gw_signal_interrupted_pc(frame);
  int waiting = sample->hide_host_wait != NULL;
  int expected_errno =
      (waiting && sample->wait_calls) || atomic_load(&sample->delivered)
          ? ERANGE
          : EDOM;
  int expected = sample->number ? sample->number : SIGWINCH;
  int queued = expected == CARRIER_QUEUED_SIGNAL;
  int valid = number == expected && packet->si_signo == expected &&
              packet->si_code == (queued ? SI_QUEUE : SI_TKILL) &&
              (!queued || packet->si_value.sival_int == sample->packet_value) &&
              packet->si_pid == getpid() && packet->si_uid == getuid() &&
              gettid() == p->tid && pthread_self() == (pthread_t)p->token &&
              (uintptr_t)__builtin_thread_pointer() == p->physical &&
              (sample->java || waiting || sample->compatibility ||
               (pc >= sample->begin && pc < sample->end)) &&
              gw_stack_contains(&borrowed.alt.stack, (uintptr_t)&cell) &&
              (uintptr_t)cell == p->logical + p->errno_offset &&
              *cell == expected_errno;

  if (waiting && valid) {
    atomic_fetch_add(&sample->wait_entered, 1);
    struct timespec delay = {.tv_nsec = HOST_WAIT_HANDLER_NS};
    valid = !syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &delay, NULL);
    ++sample->wait_calls;
  }
  if (waiting && !valid) {
    atomic_store(&sample->wait_failed, 1);
  }
  /* During the launcher unload probe, keep this real Guest frame live
   * until the Host sees the loader enter CLOSING. Bound the wait so a
   * missing ClassLoader cleanup produces a failing test. */
  int requested = 1;
  if (valid &&
      atomic_compare_exchange_strong(&sample->close_gate, &requested, 2)) {
    const struct timespec tick = {.tv_nsec = 10000000};
    for (unsigned i = 0; i < 1200 && atomic_load(&sample->close_gate) == 2;
         ++i) {
      syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, 0, &tick, NULL);
    }
    valid = atomic_load(&sample->close_gate) == 3;
  }
  if (valid && sample->compatibility && !queued) {
    valid = resume_native_handler(number);
    if (valid) {
      atomic_fetch_add(&sample->native_jumps, 1);
    }
  }
  if (valid && sample->compatibility && queued) {
    ucontext_t *context = frame;
    valid = setcontext(context) == -1 && errno == EXDEV;
    if (valid) {
      atomic_fetch_add(&sample->rejected_contexts, 1);
      context->uc_mcontext.pc = 0;
    }
  }
  if (valid) {
    atomic_fetch_add(&sample->delivered, 1);
  }

  sample->pc = pc;
  sample->tid = gettid();
  *cell = ERANGE;
  int armed = CARRIER_ARMED;
  atomic_compare_exchange_strong(&sample->phase, &armed,
                                 valid ? CARRIER_DELIVERED : CARRIER_FAILED);
}

static int bind_borrowed(void) {
  if (!on_borrowed()) {
    return ESRCH;
  }
  return bind_mask(&borrowed.logical, &worker_kernel_mask, &binding_active,
                   virtual_mask);
}

static int unbind_borrowed(void) {
  if (!on_borrowed()) {
    return ESRCH;
  }
  if (borrowed.loans) {
    return EBUSY;
  }
  return unbind_mask();
}

int embedded_carrier_signal_open(struct session *p) {
  int error;
  if (p->carrier_signal.compatibility) {
    error = embedded_recovery_prepare(&p->recovery, p->recovery_image,
                                      check_guest_context, in_borrowed_handler);
  } else {
    int (*install)(unsigned, gw_libc_context_hook) =
        dlsym(RTLD_DEFAULT, "__gw_domain_context_hook");
    error = !install || install(3, check_guest_context) ? ENOTSUP : 0;
  }
  if (error) {
    return error;
  }

  error = gw_signal_stack_allocate(&borrowed.alt);
  if (error) {
    embedded_recovery_finish(&p->recovery);
    return error;
  }
  error = embedded_signals_start();
  if (error) {
    if (error != EOWNERDEAD) {
      gw_signal_stack_release(&borrowed.alt);
      embedded_recovery_finish(&p->recovery);
    }
    return error;
  }

  uint64_t kernel = gw_nonlocal_mask_block();
  error = gw_signal_target_open(&targets, (uintptr_t)p->token, p->tid, 0, NULL,
                                &borrowed.target);
  if (!error) {
    error =
        gw_signal_actions_representative(&gw_guest_actions, borrowed.target);
  }
  if (!error) {
    struct sigaction action = {.sa_sigaction = borrowed_signal,
                               .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    error =
        gw_signal_actions_change(&gw_guest_actions, SIGWINCH, &action, NULL);
    if (!error && p->carrier_signal.compatibility) {
      const int numbers[] = {SIGUSR1, SIGUSR2, CARRIER_QUEUED_SIGNAL};
      for (size_t i = 0; i < sizeof numbers / sizeof *numbers && !error; ++i) {
        error = gw_signal_actions_change(&gw_guest_actions, numbers[i], &action,
                                         NULL);
      }
    }
  }
  gw_nonlocal_mask_restore(kernel);
  if (error) {
    int closed = embedded_carrier_signal_close();
    int finished = embedded_recovery_finish(&p->recovery);
    return closed || finished ? EOWNERDEAD : error;
  }

  borrowed.session = p;
  borrowed.logical = 0;
  if (unbind_mask) {
    p->carrier_signal.bind = bind_borrowed;
    p->carrier_signal.unbind = unbind_borrowed;
    p->carrier_signal.run_io = guest_carrier_io;
    p->carrier_signal.finish_io = guest_carrier_io_finish;
  }
  atomic_store_explicit(&borrowed.tp, p->physical, memory_order_release);
  return 0;
}

static int queue_process_batch(void) {
  const uint64_t blocked =
      SIGNAL_BIT(SIGWINCH) | SIGNAL_BIT(CARRIER_QUEUED_SIGNAL);
  struct gw_signal_publication result =
      gw_signal_target_mask(borrowed.target, blocked);
  if (result.status || result.wake_error) {
    return result.status ? result.status : result.wake_error;
  }

  pid_t pid = getpid();
  int error = kill(pid, SIGWINCH) || kill(pid, SIGWINCH) ? errno : 0;
  for (int i = 1; i <= 3 && !error; ++i) {
    const union sigval value = {.sival_int = 4200 + i};
    if (sigqueue(pid, CARRIER_QUEUED_SIGNAL, value)) {
      error = errno;
    }
  }
  if (!error && gw_signal_target_blocked_pending(borrowed.target) != blocked) {
    error = EPROTO;
  }

  result = gw_signal_target_mask(borrowed.target, 0);
  return error ? error : result.status ? result.status : result.wake_error;
}

int embedded_carrier_signal_send(struct session *p) {
  const struct carrier_signal_sample *sample = &p->carrier_signal;
  if (sample->io) {
    return guest_carrier_io_send(p, 0);
  }
  if (sample->process_batch) {
    return queue_process_batch();
  }
  int number = sample->number ? sample->number : SIGWINCH;
  pthread_t target = (pthread_t)p->token;
  if (number == CARRIER_QUEUED_SIGNAL) {
    const union sigval value = {.sival_int = sample->packet_value};
    return pthread_sigqueue(target, number, value);
  }
  return pthread_kill(target, number);
}

int embedded_carrier_signal_close(void) {
  /* The carrier has stopped the sole sender and drained its kernel queue. */
  uint64_t kernel = gw_nonlocal_mask_block();
  atomic_store_explicit(&borrowed.tp, 0, memory_order_release);
  gw_signal_actions_close(&gw_guest_actions);
  if (borrowed.target) {
    gw_signal_target_close(borrowed.target);
    gw_guest_workers_wake_error(gw_signal_target_release(borrowed.target));
    borrowed.target = NULL;
  }
  gw_nonlocal_mask_restore(kernel);

  int error = embedded_signals_stop();
  if (!error) {
    error = gw_signal_stack_release(&borrowed.alt);
  }
  if (borrowed.session) {
    int finished = embedded_recovery_finish(&borrowed.session->recovery);
    if (!error) {
      error = finished;
    }
  }
  return error;
}

extern long gw_fault_read(const void *);
extern long gw_fault_illegal(const void *);
extern long gw_fault_breakpoint(const void *);
extern long gw_fault_floating(const void *);
extern long gw_fault_floating_control(const void *);
extern long gw_fault_syscall(const void *);
extern const char gw_fault_read_pc[], gw_fault_read_resume[];
extern const char gw_fault_illegal_pc[], gw_fault_illegal_resume[];
extern const char gw_fault_breakpoint_pc[], gw_fault_breakpoint_resume[];
extern const char gw_fault_floating_pc[], gw_fault_floating_resume[];
extern const char gw_fault_floating_control_pc[];
extern const char gw_fault_syscall_pc[];

static void repair_guest_fault(int number, siginfo_t *info, void *frame) {
  struct session *p = borrowed.session;
  struct carrier_fault_sample *sample = &p->carrier_fault;
  int *cell = p->guest_errno();
  ucontext_t *context = frame;
  uintptr_t address = sample->address ? (uintptr_t)sample->address : sample->pc;
  int payload = number == SIGSYS ? (uintptr_t)info->si_call_addr == address &&
                                       info->si_syscall == SYS_getppid &&
                                       info->si_arch == AUDIT_ARCH_AARCH64
                                 : (uintptr_t)info->si_addr == address;
  int valid = number == sample->number && info->si_signo == number &&
              info->si_code == sample->code && payload &&
              gw_signal_interrupted_pc(context) == sample->pc &&
              (uintptr_t)__builtin_thread_pointer() == p->physical &&
              gw_stack_contains(&borrowed.alt.stack, (uintptr_t)&cell) &&
              gettid() == p->tid && pthread_self() == (pthread_t)p->token &&
              (uintptr_t)cell == p->logical + p->errno_offset && *cell == EDOM;

  /* Resume the kernel frame at the next instruction, even if a test
   * assertion failed. The coordinator will retain the failed observation. */
  context->uc_mcontext.pc = sample->resume;
  *cell = ERANGE;
  atomic_store_explicit(&sample->handled, valid ? 1 : -1, memory_order_release);
}

int embedded_carrier_fault_open(struct session *p) {
  struct carrier_fault_sample *sample = &p->carrier_fault;
  switch (sample->number) {
    case SIGSEGV:
    case SIGBUS:
      sample->access = gw_fault_read;
      sample->pc = (uintptr_t)gw_fault_read_pc;
      sample->resume = (uintptr_t)gw_fault_read_resume;
      break;
    case SIGILL:
      sample->access = gw_fault_illegal;
      sample->pc = (uintptr_t)gw_fault_illegal_pc;
      sample->resume = (uintptr_t)gw_fault_illegal_resume;
      break;
    case SIGTRAP:
      sample->access = gw_fault_breakpoint;
      sample->pc = (uintptr_t)gw_fault_breakpoint_pc;
      sample->resume = (uintptr_t)gw_fault_breakpoint_resume;
      break;
    case SIGFPE:
      if (sample->injected) {
        sample->access = gw_fault_floating_control;
        sample->pc = (uintptr_t)gw_fault_floating_control_pc;
        sample->resume = sample->pc;
      } else {
        sample->access = gw_fault_floating;
        sample->pc = (uintptr_t)gw_fault_floating_pc;
        sample->resume = (uintptr_t)gw_fault_floating_resume;
      }
      break;
    case SIGSYS:
      sample->access = gw_fault_syscall;
      sample->pc = (uintptr_t)gw_fault_syscall_pc;
      sample->resume = sample->pc;
      break;
    default:
      return EINVAL;
  }

  int error = gw_signal_stack_allocate(&borrowed.alt);
  if (error) {
    return error;
  }
  borrowed.session = p;
  borrowed.logical = 0;
  uint64_t mask = gw_nonlocal_mask_block();
  gw_guest_signals_init(NULL, 0);
  struct sigaction action = {.sa_sigaction = repair_guest_fault,
                             .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&action.sa_mask);
  error = gw_signal_actions_change(&gw_guest_actions, sample->number, &action,
                                   NULL);
  gw_nonlocal_mask_restore(mask);
  if (error) {
    gw_signal_stack_release(&borrowed.alt);
    return error;
  }

  sample->dispatch = dispatch_fault;
  return 0;
}

int embedded_carrier_fault_close(void) {
  uint64_t mask = gw_nonlocal_mask_block();
  gw_signal_actions_close(&gw_guest_actions);
  gw_nonlocal_mask_restore(mask);
  return gw_signal_stack_release(&borrowed.alt);
}
