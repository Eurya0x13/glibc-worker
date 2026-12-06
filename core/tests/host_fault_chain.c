#define _GNU_SOURCE
#include "host_fault_chain.h"
#include "signal-stack.h"
#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#if defined(__x86_64__) && !defined(__ANDROID__)
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#endif

extern const char gw_test_fault_pc[], gw_test_fault_resume[];
extern int gw_test_fault(void);

struct callback_state {
  int (*loaded_callback)(int);
  _Atomic int entered, unblock, calls;
  int carrier;
};

struct job {
  struct callback_state *state;
  _Atomic(struct gw_host_fault_route *) route;
  _Atomic int returned, verify_host;
};

static struct sigaction cached;
static _Atomic unsigned native_faults, external;

static void resume(void *frame) {
  ucontext_t *context = frame;
#if defined(__x86_64__)
  context->uc_mcontext.gregs[REG_RIP] = (greg_t)gw_test_fault_resume;
#else
  context->uc_mcontext.pc = (uintptr_t)gw_test_fault_resume;
#endif
}

static void host_handler(int number, siginfo_t *info, void *frame) {
  if (number != SIGILL) {
    _exit(3);
  }
  if (info->si_code == SI_TKILL) {
    atomic_fetch_add(&external, 1);
  } else if (info->si_code > 0 &&
             gw_signal_interrupted_pc(frame) == (uintptr_t)gw_test_fault_pc) {
    atomic_fetch_add(&native_faults, 1);
    resume(frame);
  } else {
    _exit(4);
  }
}

static void vm_handler(int number, siginfo_t *info, void *frame) {
  cached.sa_sigaction(number, info, frame);
}

static int guest_handler(int number, siginfo_t *info, void *frame,
                         void *opaque) {
  struct callback_state *state = opaque;
  if (number != SIGILL || info->si_code <= 0 || gettid() != state->carrier ||
      gw_signal_interrupted_pc(frame) != (uintptr_t)gw_test_fault_pc) {
    _exit(5);
  }

  atomic_store(&state->entered, 1);
  while (!atomic_load(&state->unblock)) {
    atomic_signal_fence(memory_order_acquire);
  }
  if (state->loaded_callback(41) != 83) {
    _exit(6);
  }
  atomic_fetch_add(&state->calls, 1);
  resume(frame);
  return 1;
}

static void await(const _Atomic int *value) {
  const struct timespec delay = {.tv_nsec = 1000000};
  for (int i = 0; i < 4000; ++i) {
    if (atomic_load(value)) {
      return;
    }
    nanosleep(&delay, NULL);
  }
  assert(0 && "timed out waiting for signal test");
}

static void *run(void *opaque) {
  struct job *job = opaque;
  struct callback_state *state = job->state;
  state->carrier = gettid();
  struct gw_host_fault_route_config config = {
      .begin = (uintptr_t)gw_test_fault_pc,
      .end = (uintptr_t)gw_test_fault_resume,
      .dispatch = guest_handler,
      .context = state,
  };
  struct gw_host_fault_route *route, *duplicate;
  assert(gw_host_fault_chain_publish(SIGILL, &config, &route) == 0);
  assert(gw_host_fault_chain_publish(SIGILL, &config, &duplicate) == EEXIST);
  atomic_store(&job->route, route);

  assert(gw_test_fault() == 83);
  atomic_store(&job->returned, 1);
  await(&job->verify_host);
  assert(gw_test_fault() == 83);
  return NULL;
}

static struct callback_state *map_state(size_t page, int (*callback)(int)) {
  struct callback_state *state = mmap(NULL, page, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(state != MAP_FAILED);
  *state = (struct callback_state){.loaded_callback = callback};
  return state;
}

static void concurrent_routes(size_t page, const char *image, void *consumer) {
  int (*callback)(int) = dlsym(consumer, "gw_test_loaded_callback");
  assert(callback);
  struct callback_state *old = map_state(page, callback);
  struct callback_state *next = map_state(page, callback);
  struct job a = {.state = old}, b = {.state = next};
  pthread_t first, second;
  int retained;
  assert(pthread_create(&first, NULL, run, &a) == 0);
  await(&old->entered);
  assert(pthread_create(&second, NULL, run, &b) == 0);
  await(&next->entered);

  struct gw_host_fault_route *old_route = atomic_load(&a.route);
  assert(gw_host_fault_chain_retire(old_route) == EBUSY);
  assert(gw_host_fault_chain_close(SIGILL, &retained) == EBUSY);
  assert(dlclose(consumer) == 0);
  void *resident = dlopen(image, RTLD_NOW | RTLD_NOLOAD);
  assert(resident && dlclose(resident) == 0);

  atomic_store(&next->unblock, 1);
  await(&b.returned);
  assert(atomic_load(&next->calls) == 1);
  assert(gw_host_fault_chain_retire(atomic_load(&b.route)) == 0);
  assert(munmap(next, page) == 0);
  atomic_store(&b.verify_host, 1);
  assert(pthread_join(second, NULL) == 0);
  assert(atomic_load(&native_faults) == 1);

  assert(pthread_kill(pthread_self(), SIGILL) == 0);
  assert(atomic_load(&external) == 1);
  assert(gw_host_fault_chain_retire(old_route) == EBUSY);
  atomic_store(&old->unblock, 1);
  await(&a.returned);
  assert(atomic_load(&old->calls) == 1);
  assert(gw_host_fault_chain_retire(old_route) == 0);
  assert(munmap(old, page) == 0);
  atomic_store(&a.verify_host, 1);
  assert(pthread_join(first, NULL) == 0);
  assert(atomic_load(&native_faults) == 2);
}

#if defined(__x86_64__)
extern const char gw_test_fpe_pc[], gw_test_fpe_resume[];
extern int gw_test_fpe(void);

static volatile sig_atomic_t fpe_hits;

static int repair_fpe(int number, siginfo_t *info, void *frame, void *unused) {
  (void)unused;
  ucontext_t *context = frame;
  assert(number == SIGFPE && info->si_code == FPE_FLTINV);
  assert((uintptr_t)info->si_addr == (uintptr_t)gw_test_fpe_pc &&
         gw_signal_interrupted_pc(context) == (uintptr_t)gw_test_fpe_pc);
  context->uc_mcontext.gregs[REG_RIP] = (greg_t)gw_test_fpe_resume;
  ++fpe_hits;
  return 1;
}

static void hardware_fpe(void) {
  const struct gw_host_fault_route_config config = {
      .begin = (uintptr_t)gw_test_fpe_pc,
      .end = (uintptr_t)gw_test_fpe_resume,
      .dispatch = repair_fpe};
  struct gw_host_fault_route *route;
  assert(gw_host_fault_chain_install(SIGFPE) == 0);
  assert(gw_host_fault_chain_publish(SIGFPE, &config, &route) == 0);
  assert(gw_test_fpe() == 83 && fpe_hits == 1);
  assert(gw_host_fault_chain_retire(route) == 0);
  int retained;
  assert(gw_host_fault_chain_close(SIGFPE, &retained) == 0 && !retained);
}
#endif

#if defined(__x86_64__) && !defined(__ANDROID__)
extern const char gw_test_syscall_return[], gw_test_syscall_end[];
extern long gw_test_syscall(void);

static int repair_syscall(int number, siginfo_t *info, void *frame,
                          void *unused) {
  (void)unused;
  assert(number == SIGSYS && info->si_code > 0 &&
         info->si_syscall == SYS_getpid);
  ucontext_t *context = frame;
  assert(gw_signal_interrupted_pc(context) ==
         (uintptr_t)gw_test_syscall_return);
  context->uc_mcontext.gregs[REG_RAX] = 83;
  return 1;
}

static void syscall_fault(void) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    const struct gw_host_fault_route_config config = {
        .begin = (uintptr_t)gw_test_syscall_return,
        .end = (uintptr_t)gw_test_syscall_end,
        .dispatch = repair_syscall};
    struct gw_host_fault_route *route;
    assert(!gw_host_fault_chain_install(SIGSYS));
    assert(!gw_host_fault_chain_publish(SIGSYS, &config, &route));

    /* Install only in the test child. Linux reports its following PC. */
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_getpid, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {.len = sizeof filter / sizeof filter[0],
                                 .filter = filter};
    assert(!prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    assert(!prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program));
    assert(gw_test_syscall() == 83);
    assert(!gw_host_fault_chain_retire(route));
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
#endif

int main(int argc, char **argv) {
  assert(argc == 2 || (argc == 3 && !strcmp(argv[2], "--retained")));
  int simulate_vm = argc == 3;
  void *consumer = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  void *pin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
  assert(consumer && pin);
  long page = sysconf(_SC_PAGESIZE);
  assert(page > 0);
  struct sigaction before, after,
      action = {.sa_sigaction = host_handler,
                .sa_flags = SA_SIGINFO | SA_RESTART};
  assert(sigemptyset(&action.sa_mask) == 0);
  assert(sigaddset(&action.sa_mask, SIGUSR1) == 0);
  assert(sigaction(SIGILL, &action, &before) == 0);
  assert(gw_host_fault_chain_install(SIGWINCH) == EINVAL);
  assert(gw_host_fault_chain_install(SIGILL) == 0);
  assert(gw_host_fault_chain_install(SIGILL) == EALREADY);

  if (simulate_vm) {
    action.sa_sigaction = vm_handler;
    assert(sigaction(SIGILL, &action, &cached) == 0);
  }
  concurrent_routes((size_t)page, argv[1], consumer);
  assert(dlclose(pin) == 0);
  assert(!dlopen(argv[1], RTLD_NOW | RTLD_NOLOAD));

  int retained;
  assert(gw_host_fault_chain_close(SIGILL, &retained) == 0);
  assert(retained == simulate_vm);
  assert(sigaction(SIGILL, NULL, &after) == 0);
  assert(after.sa_sigaction == (simulate_vm ? vm_handler : host_handler));
  assert(after.sa_flags & SA_RESTART);
  assert(sigismember(&after.sa_mask, SIGUSR1) == 1);
  assert(gw_test_fault() == 83 && atomic_load(&native_faults) == 3);
  assert(sigaction(SIGILL, &before, NULL) == 0);
#if defined(__x86_64__)
  hardware_fpe();
#ifndef __ANDROID__
  syscall_fault();
#endif
#endif
  return 0;
}
