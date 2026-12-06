#define _GNU_SOURCE
#include "borrowed-platform.h"
#include "host_fault_chain.h"
#include "raw_syscall.h"

#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

extern uintptr_t test_platform_host(int pid, int tid, int number, uintptr_t);
extern uintptr_t test_borrowed_platform_swap(
    struct domain *, struct domain *, const struct gw_borrowed_host_stack *,
    uintptr_t);
extern void test_platform_handler(int, siginfo_t *, void *);
extern void domain_start(void);
extern const char guest_trap_pc[], guest_trap_resume[];

static _Alignas(16) unsigned char guest_stack[65536];
static _Alignas(16) unsigned char alternate_stack[65536];
static struct domain host, guest;
static struct gw_borrowed_host_stack stacks;
static volatile sig_atomic_t entries;
static int pid, tid, watched_signal;
static const uintptr_t guest_marker = 0x1234, host_marker = 0x5678;
static const uintptr_t nested_marker = 0x9abc;

void test_platform_record(int number, siginfo_t *info, void *opaque,
                          uintptr_t live) {
  const ucontext_t *frame = opaque;
  sigset_t mask;
  char stack_address;
  uintptr_t address = (uintptr_t)&stack_address;
  uintptr_t low = number == SIGUSR2 ? stacks.alternate_low : stacks.low;
  uintptr_t high = number == SIGUSR2 ? stacks.alternate_high : stacks.high;
  if (number != watched_signal || info->si_code != SI_TKILL || address < low ||
      address >= high || sigprocmask(SIG_SETMASK, NULL, &mask) ||
      sigismember(&mask, number) || !sigismember(&mask, SIGWINCH)) {
    _exit(31);
  }

  if (++entries == 1) {
    uintptr_t expected = 0;
    if (gw_borrowed_platform_signal_x18(&expected) || expected != host_marker ||
        live != expected || frame->uc_mcontext.regs[18] != guest_marker ||
        test_platform_host(pid, tid, number, nested_marker) != nested_marker) {
      _exit(32);
    }
  } else if (entries != 2 || live != nested_marker ||
             frame->uc_mcontext.regs[18] != nested_marker) {
    _exit(33);
  }
}

static void occupy_guest(void *unused) {
  (void)unused;
  __asm__ volatile("mov x18, %0" : : "r"(guest_marker) : "memory");
  long result = gw_raw3(SYS_tgkill, pid, tid, watched_signal);
  uintptr_t live;
  __asm__ volatile("mov %0, x18" : "=r"(live));
  if (result || live != guest_marker) {
    _exit(34);
  }

  domain_swap(&guest, &host);
  _exit(35);
}

static void seed_guest(void (*entry)(void *)) {
  guest = (struct domain){.sp = (uintptr_t)(guest_stack + sizeof guest_stack),
                          .tp = (uintptr_t)__builtin_thread_pointer(),
                          .pc = (uintptr_t)domain_start};
  guest.saved[1] = (uintptr_t)entry;
}

static void assert_nested_delivery(int number) {
  watched_signal = number;
  entries = 0;
  seed_guest(occupy_guest);

  assert(test_borrowed_platform_swap(&host, &guest, &stacks, host_marker) ==
         host_marker);
  assert(entries == 2);
  uintptr_t inactive = 0;
  assert(gw_borrowed_platform_signal_x18(&inactive) == ENOENT);
}

static void guest_trap(void *unused) {
  (void)unused;
  __asm__ volatile(
      "mov x18, %0\n"
      ".global guest_trap_pc, guest_trap_resume\n"
      "guest_trap_pc: brk #0\n"
      "guest_trap_resume:\n"
      :
      : "r"(guest_marker)
      : "memory");
  uintptr_t live;
  __asm__ volatile("mov %0, x18" : "=r"(live));
  if (live != guest_marker) {
    _exit(36);
  }
  domain_swap(&guest, &host);
  _exit(37);
}

static void unexpected_host_fault(int number, siginfo_t *info, void *context) {
  (void)number;
  (void)info;
  (void)context;
  _exit(38);
}

static int repair_guest_trap(int number, siginfo_t *info, void *context,
                             void *unused) {
  (void)unused;
  ucontext_t *frame = context;
  uintptr_t live;
  __asm__ volatile("mov %0, x18" : "=r"(live));
  if (number != SIGTRAP || info->si_code <= 0 || live != host_marker ||
      frame->uc_mcontext.regs[18] != guest_marker ||
      frame->uc_mcontext.pc != (uintptr_t)guest_trap_pc) {
    _exit(39);
  }
  frame->uc_mcontext.pc = (uintptr_t)guest_trap_resume;
  return 1;
}

static void assert_fault_routes(void) {
  struct gw_host_fault_route_config config = {
      .begin = (uintptr_t)guest_trap_pc,
      .end = (uintptr_t)guest_trap_resume,
      .dispatch = repair_guest_trap,
  };
  struct gw_host_fault_route *route;
  assert(!gw_host_fault_chain_publish(SIGTRAP, &config, &route));
  seed_guest(guest_trap);
  assert(test_borrowed_platform_swap(&host, &guest, &stacks, host_marker) ==
         host_marker);
  assert(!gw_host_fault_chain_retire(route));

  const int faults[] = {SIGTRAP, SIGSEGV};
  for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; ++i) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
      seed_guest(guest_trap);
      struct domain *target = faults[i] == SIGTRAP ? &guest : NULL;
      test_borrowed_platform_swap(&host, target, &stacks, host_marker);
      _exit(40);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == faults[i]);
  }
}

int main(void) {
  pid = getpid();
  tid = (int)syscall(SYS_gettid);
  struct sigaction predecessor = {.sa_sigaction = test_platform_handler,
                                  .sa_flags = SA_SIGINFO | SA_NODEFER};
  assert(!sigemptyset(&predecessor.sa_mask));
  assert(!sigaddset(&predecessor.sa_mask, SIGWINCH));
  assert(!sigaction(SIGUSR1, &predecessor, NULL));
  predecessor.sa_flags |= SA_ONSTACK;
  assert(!sigaction(SIGUSR2, &predecessor, NULL));
  struct sigaction fault = {.sa_sigaction = unexpected_host_fault,
                            .sa_flags = SA_SIGINFO | SA_ONSTACK};
  assert(!sigaction(SIGTRAP, &fault, NULL));
  assert(!sigaction(SIGSEGV, &fault, NULL));
  assert(!gw_host_fault_chain_install(SIGTRAP));

  stack_t alternate = {.ss_sp = alternate_stack,
                       .ss_size = sizeof alternate_stack};
  stack_t original_alternate;
  assert(!sigaltstack(&alternate, &original_alternate));
  assert(!gw_borrowed_platform_stack(&stacks));
  assert(!gw_borrowed_platform_install());
  assert(!gw_borrowed_platform_verify());
  assert_nested_delivery(SIGUSR1);
  assert_nested_delivery(SIGUSR2);
  assert_fault_routes();

  struct sigaction original, changed = {.sa_handler = SIG_IGN};
  assert(!sigemptyset(&changed.sa_mask));
  assert(!sigaction(SIGURG, &changed, &original));
  assert(gw_borrowed_platform_verify() == EOWNERDEAD);
  assert(!sigaction(SIGURG, &original, NULL));
  assert(gw_borrowed_platform_verify() == EOWNERDEAD);

  assert(!gw_borrowed_platform_restore());
  assert(!sigaltstack(&original_alternate, NULL));
  struct sigaction restored;
  assert(!sigaction(SIGUSR2, NULL, &restored));
  assert(restored.sa_sigaction == predecessor.sa_sigaction);
  assert((restored.sa_flags & (SA_SIGINFO | SA_NODEFER | SA_ONSTACK)) ==
         predecessor.sa_flags);
  assert(sigismember(&restored.sa_mask, SIGWINCH));
  puts(
      "Borrowed x18 gateway restored nested delivery, stacks, mask and action");
}
