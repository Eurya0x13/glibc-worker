#include "shared.h"

static __thread struct cell state = {.value = 19};

struct cell *guest_cell(void) {
  return &state;
}

/* Only the two registered carriers are explicit send targets in this test.
 * No loader call, allocation or I/O is permissible from this handler. */
void guest_notification(int number, siginfo_t *info, void *context) {
  _Static_assert(ATOMIC_POINTER_LOCK_FREE == 2,
                 "lock-free ARM64 stack snapshot");
  sigset_t current;
  uintptr_t sp;
  __asm__ volatile("mov %0, sp" : "=r"(sp));
  if (context && number == SIGWINCH && info->si_code == SI_TKILL &&
      sigprocmask(SIG_SETMASK, NULL, &current) == 0) {
    atomic_store_explicit(&state.handler_sp, sp, memory_order_relaxed);
    state.handler_mask = sigismember(&current, SIGWINCH) == 1 &&
                         sigismember(&current, SIGUSR1) == 1;
    state.seen = number;
  }
}
