#define _GNU_SOURCE
#include "carrier-signals.h"
#include "carrier-signal-io.h"
#include "guest-signal-dispatch.h"
#include "host-wait-probe.h"
#include "nonlocal-mask.h"
#include "../recovery/owner-recovery.h"
#include "signal-stack.h"
#include <dlfcn.h>
#include <errno.h>
#include <linux/audit.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <time.h>

#define SIGNAL_BIT(number) (UINT64_C(1) << ((number) - 1))

static const uint64_t probe_signals =
    SIGNAL_BIT(SIGWINCH) | SIGNAL_BIT(SIGUSR1) | SIGNAL_BIT(SIGUSR2) |
    SIGNAL_BIT(CARRIER_QUEUED_SIGNAL);

static struct session *session;

int embedded_signals_start(void) {
  return gw_borrowed_signals_start(WORKER_NOTIFICATION, probe_signals);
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
      gettid() != p->tid || pthread_self() != (pthread_t)p->carrier.token ||
      (uintptr_t)__builtin_thread_pointer() != p->physical ||
      !gw_stack_contains(gw_borrowed_signal_stack(), (uintptr_t)&index)) {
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
  struct session *p = session;
  struct carrier_signal_sample *sample = &p->carrier_signal;
  if (sample->process_batch) {
    process_signal(p, number, packet);
    return;
  }
  int *cell = p->carrier.errno_slot();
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
              gettid() == p->tid &&
              pthread_self() == (pthread_t)p->carrier.token &&
              (uintptr_t)__builtin_thread_pointer() == p->physical &&
              (sample->java || waiting || sample->compatibility ||
               (pc >= sample->begin && pc < sample->end)) &&
              gw_stack_contains(gw_borrowed_signal_stack(), (uintptr_t)&cell) &&
              (uintptr_t)cell == p->carrier.tp + p->carrier.errno_offset &&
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
      gw_signal_set_pc(context, 0);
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

static void interrupt_host_wait(void *context, void *frame) {
  struct carrier_signal_sample *sample = context;
  if (sample->hide_host_wait) {
    atomic_fetch_add(&sample->wait_hidden, sample->hide_host_wait(frame));
  }
}

static void delivery_failed(void *context, int error) {
  (void)error;
  struct carrier_signal_sample *sample = context;
  atomic_store(&sample->phase, CARRIER_FAILED);
}

static int accept_delivery(void *context,
                           const struct gw_signal_delivery *delivery) {
  struct carrier_signal_sample *sample = context;
  if (sample->process_batch && delivery->source != GW_SIGNAL_PROCESS) {
    delivery_failed(sample, EPROTO);
    return 0;
  }
  return 1;
}

static struct gw_borrowed_signal_endpoint endpoint(const struct session *p) {
  return (struct gw_borrowed_signal_endpoint){.physical = p->physical,
                                              .token = p->carrier.token,
                                              .ticket = p->carrier.ticket,
                                              .tid = p->tid,
                                              .enter = p->carrier.enter,
                                              .leave = p->carrier.leave};
}

int embedded_carrier_signal_open(struct session *p) {
  int error;
  if (p->carrier_signal.compatibility) {
    error = embedded_recovery_prepare(&p->recovery, p->recovery_image,
                                      gw_borrowed_signal_check_context,
                                      gw_borrowed_signal_in_handler);
  } else {
    int (*install)(unsigned, gw_libc_context_hook) =
        dlsym(RTLD_DEFAULT, "__gw_domain_context_hook");
    error =
        !install || install(3, gw_borrowed_signal_check_context) ? ENOTSUP : 0;
  }
  if (error) {
    return error;
  }

  struct gw_borrowed_signal_endpoint receiver = endpoint(p);
  receiver.context = &p->carrier_signal;
  receiver.interrupt = interrupt_host_wait;
  receiver.accept = accept_delivery;
  receiver.failed = delivery_failed;
  session = p;
  error =
      gw_borrowed_signal_open(&receiver, WORKER_NOTIFICATION, probe_signals);
  if (error) {
    if (error != EOWNERDEAD) {
      embedded_recovery_finish(&p->recovery);
    }
    return error;
  }

  uint64_t kernel = gw_nonlocal_mask_block();
  {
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

  if (gw_borrowed_signal_has_mask_binding()) {
    p->carrier_signal.bind = gw_borrowed_signal_bind;
    p->carrier_signal.unbind = gw_borrowed_signal_unbind;
    p->carrier_signal.run_io = guest_carrier_io;
    p->carrier_signal.finish_io = guest_carrier_io_finish;
  }
  return 0;
}

static int queue_process_batch(void) {
  const uint64_t blocked =
      SIGNAL_BIT(SIGWINCH) | SIGNAL_BIT(CARRIER_QUEUED_SIGNAL);
  struct gw_signal_publication result =
      gw_signal_target_mask(gw_borrowed_signal_target(), blocked);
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
  if (!error && gw_signal_target_blocked_pending(gw_borrowed_signal_target()) !=
                    blocked) {
    error = EPROTO;
  }

  result = gw_signal_target_mask(gw_borrowed_signal_target(), 0);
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
  pthread_t target = (pthread_t)p->carrier.token;
  if (number == CARRIER_QUEUED_SIGNAL) {
    const union sigval value = {.sival_int = sample->packet_value};
    return pthread_sigqueue(target, number, value);
  }
  return pthread_kill(target, number);
}

int embedded_carrier_signal_close(void) {
  int error = gw_borrowed_signal_close();
  if (session) {
    int finished = embedded_recovery_finish(&session->recovery);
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
  struct session *p = session;
  struct carrier_fault_sample *sample = &p->carrier_fault;
  int *cell = p->carrier.errno_slot();
  ucontext_t *context = frame;
  uintptr_t address = sample->address ? (uintptr_t)sample->address : sample->pc;
#if defined(__x86_64__)
  const unsigned audit_arch = AUDIT_ARCH_X86_64;
  if (number == SIGTRAP) {
    /* Linux's INT3 signal reports the following RIP and a null si_addr. */
    address = 0;
  }
#else
  const unsigned audit_arch = AUDIT_ARCH_AARCH64;
#endif
  int payload = number == SIGSYS ? (uintptr_t)info->si_call_addr == address &&
                                       info->si_syscall == SYS_getppid &&
                                       info->si_arch == audit_arch
                                 : (uintptr_t)info->si_addr == address;
  int valid = number == sample->number && info->si_signo == number &&
              info->si_code == sample->code && payload &&
              gw_signal_interrupted_pc(context) == sample->pc &&
              (uintptr_t)__builtin_thread_pointer() == p->physical &&
              gw_stack_contains(gw_borrowed_signal_stack(), (uintptr_t)&cell) &&
              gettid() == p->tid &&
              pthread_self() == (pthread_t)p->carrier.token &&
              (uintptr_t)cell == p->carrier.tp + p->carrier.errno_offset &&
              *cell == EDOM;

  /* Resume the kernel frame at the next instruction, even if a test
   * assertion failed. The coordinator will retain the failed observation. */
  gw_signal_set_pc(context, sample->resume);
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
      sample->access = gw_fault_floating;
      sample->pc = (uintptr_t)gw_fault_floating_pc;
      sample->resume = (uintptr_t)gw_fault_floating_resume;
#if defined(__aarch64__)
      if (sample->injected) {
        sample->access = gw_fault_floating_control;
        sample->pc = (uintptr_t)gw_fault_floating_control_pc;
        sample->resume = sample->pc;
      }
#endif
      break;
    case SIGSYS:
      sample->access = gw_fault_syscall;
      sample->pc = (uintptr_t)gw_fault_syscall_pc;
      sample->resume = sample->pc;
      break;
    default:
      return EINVAL;
  }

  session = p;
  struct gw_borrowed_signal_endpoint receiver = endpoint(p);
  struct sigaction action = {.sa_sigaction = repair_guest_fault,
                             .sa_flags = SA_SIGINFO | SA_ONSTACK};
  sigemptyset(&action.sa_mask);
  int error = gw_borrowed_signal_fault_open(&receiver, sample->number, &action);
  if (error) {
    return error;
  }

  sample->dispatch = gw_borrowed_signal_fault_dispatch;
  return 0;
}

int embedded_carrier_fault_close(void) {
  return gw_borrowed_signal_fault_close();
}
