#define _GNU_SOURCE
#include "raw_syscall.h"
#include "signal-execution.h"
#include "signal-router.h"
#include "signals.h"

#include <assert.h>
#include <stdio.h>

extern uintptr_t test_platform_host(int pid, int tid, int number, uintptr_t);
extern uintptr_t test_platform_swap(struct domain *, struct domain *,
                                    uintptr_t);
extern int test_platform_execute(struct gw_signal_execution *, ucontext_t *,
                                 uintptr_t);
extern void test_platform_handler(int, siginfo_t *, void *);
extern void domain_start(void);

static _Alignas(16) unsigned char host_shadow[4096], guest_stack[65536];
static _Alignas(16) unsigned char guest_tls[16];
static struct gw_signal_execution execution;
static volatile sig_atomic_t stage, deliveries;
static const uintptr_t guest_value = 0x1234abcd;
static uintptr_t interrupted_host, suspended_host;
static pid_t process, thread;

enum { HOST, GUEST, ANCHOR_HOST, ANCHOR_GUEST };

void test_platform_record(int number, siginfo_t *info, void *opaque,
                          uintptr_t platform) {
  ucontext_t *frame = opaque;
  uintptr_t expected_platform = stage == GUEST || stage == ANCHOR_GUEST
                                    ? suspended_host
                                    : interrupted_host;
  uintptr_t expected_frame = stage == GUEST ? guest_value : interrupted_host;
  if (number != SIGWINCH || info->si_code != SI_TKILL ||
      platform != expected_platform ||
      frame->uc_mcontext.regs[18] != expected_frame) {
    _exit(31);
  }

  ++deliveries;
  if (stage == ANCHOR_HOST) {
    stage = ANCHOR_GUEST;
    if (test_platform_execute(&execution, frame, suspended_host) != 42) {
      _exit(34);
    }
  }
}

__attribute__((no_stack_protector)) static void notify_host(void) {
  /* Only the production signal entry may reach Host libc from this stack. */
  __asm__ volatile("mov x18, %0" : : "r"(guest_value) : "memory");
  long error = gw_raw3(SYS_tgkill, process, thread, SIGWINCH);
  uintptr_t restored;
  __asm__ volatile("mov %0, x18" : "=r"(restored));
  if (error || restored != guest_value) {
    gw_raw3(SYS_exit_group, 32, 0, 0);
  }
}

__attribute__((no_stack_protector)) static void guest(struct exchange *e) {
  notify_host();
  e->swap(&e->guest, &e->host);
  gw_raw3(SYS_exit_group, 33, 0, 0);
}

__attribute__((no_stack_protector)) static void anchored_guest(
    struct gw_signal_execution *e) {
  stack_t host_stack;
  stack_t no_alternate = {.ss_flags = SS_DISABLE};
  if (gw_raw3(SYS_sigaltstack, (long)&no_alternate, (long)&host_stack, 0)) {
    gw_raw3(SYS_exit_group, 35, 0, 0);
  }
  uint64_t signal = UINT64_C(1) << (SIGWINCH - 1);
  if (gw_raw4(SYS_rt_sigprocmask, SIG_UNBLOCK, (long)&signal, 0, 8)) {
    gw_raw3(SYS_exit_group, 35, 0, 0);
  }
  notify_host();

  uint64_t all = UINT64_MAX;
  if (gw_raw4(SYS_rt_sigprocmask, SIG_SETMASK, (long)&all, 0, 8) ||
      gw_raw3(SYS_sigaltstack, (long)&host_stack, 0, 0)) {
    gw_raw3(SYS_exit_group, 36, 0, 0);
  }
  e->result = 42;
  e->phase = GW_SIGNAL_EXECUTION_DONE;
  e->swap(&e->guest, &e->host);
  gw_raw3(SYS_exit_group, 37, 0, 0);
}

int main(void) {
  process = getpid();
  thread = (pid_t)syscall(SYS_gettid);
  assert(!signal_router_init());
  assert(!gw_nonlocal_init());

  struct exchange exchange = {.swap = domain_swap, .host_tid = thread};
  struct signal_slot *slot = signal_acquire(&exchange);
  assert(slot && atomic_load(&slot->tid) == thread);
  const struct sigaction action = {.sa_sigaction = test_platform_handler,
                                   .sa_flags = SA_SIGINFO | SA_ONSTACK};
  assert(!sigaction(SIGWINCH, &action, NULL));

  interrupted_host = (uintptr_t)host_shadow + 16;
  suspended_host = (uintptr_t)host_shadow + 32;
  assert(test_platform_host(process, thread, SIGWINCH, interrupted_host) ==
         interrupted_host);
  assert(deliveries == 1);

  stage = GUEST;
  exchange.guest.tp = (uintptr_t)guest_tls;
  exchange.guest.pc = (uintptr_t)domain_start;
  exchange.guest.sp = (uintptr_t)(guest_stack + sizeof guest_stack);
  exchange.guest.saved[0] = (uintptr_t)&exchange;
  exchange.guest.saved[1] = (uintptr_t)guest;
  assert(test_platform_swap(&exchange.host, &exchange.guest, suspended_host) ==
         suspended_host);
  assert(deliveries == 2);

  stage = ANCHOR_HOST;
  suspended_host = (uintptr_t)host_shadow + 48;
  execution.version = GW_SIGNAL_EXECUTION_VERSION;
  execution.phase = GW_SIGNAL_EXECUTION_PREPARED;
  execution.swap = domain_swap;
  execution.abort.tp = exchange.guest.tp;
  execution.guest =
      (struct domain){.tp = exchange.guest.tp,
                      .pc = (uintptr_t)domain_start,
                      .sp = (uintptr_t)(guest_stack + sizeof guest_stack)};
  execution.guest.saved[0] = (uintptr_t)&execution;
  execution.guest.saved[1] = (uintptr_t)anchored_guest;
  assert(test_platform_host(process, thread, SIGWINCH, interrupted_host) ==
         interrupted_host);
  assert(deliveries == 4 && atomic_load(&slot->host_resume) == &exchange.host);

  signal_release(slot);
  assert(!signal_router_restore());
  puts("ARM64 signal entry restored live, suspended and nested Host x18");
}
