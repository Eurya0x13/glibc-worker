#define _GNU_SOURCE
#include "borrowed-platform.h"
#include "borrowed-platform-layout.h"
#include "signal-contract-internal.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define HIDDEN __attribute__((visibility("hidden")))
#define GW_SA_RESTORER 0x04000000UL
#define SIGNAL_BIT(n) (UINT64_C(1) << ((n) - 1))
#define UNMASKABLE (SIGNAL_BIT(SIGKILL) | SIGNAL_BIT(SIGSTOP))

struct kernel_action {
  uintptr_t entry, flags, restorer;
  uint64_t mask;
};

struct platform_carrier {
  _Atomic uintptr_t tp;
  const struct domain *host;
  struct gw_borrowed_host_stack stack;
  int reserved;
};

struct platform_block {
  struct platform_carrier slots[GW_PLATFORM_BLOCK_SIZE];
  _Atomic(struct platform_block *) next;
};

_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "signal carrier publication");
_Static_assert(offsetof(ucontext_t, uc_sigmask) == 40, "kernel mask ABI");
_Static_assert(offsetof(ucontext_t, uc_mcontext.sp) == 432, "ARM64 kernel SP");
_Static_assert(offsetof(ucontext_t, uc_mcontext.pc) == 440, "ARM64 kernel PC");
_Static_assert(offsetof(siginfo_t, si_code) == 8, "Linux signal code ABI");
_Static_assert(sizeof(struct kernel_action) == 32, "kernel action ABI");
_Static_assert(offsetof(struct kernel_action, mask) == 24, "kernel action ABI");
_Static_assert(offsetof(struct domain, sp) == 0, "ARM64 saved SP");
_Static_assert(offsetof(struct domain, saved[12]) == 120, "ARM64 saved x18");
_Static_assert(offsetof(struct domain, saved[21]) == 192, "ARM64 saved FPCR");
_Static_assert(offsetof(struct platform_carrier, host) == 8, "carrier ABI");
_Static_assert(offsetof(struct platform_carrier, stack) == 16, "carrier ABI");
_Static_assert(offsetof(struct platform_carrier, stack.alternate_low) == 32,
               "carrier ABI");
_Static_assert(sizeof(struct platform_carrier) == GW_PLATFORM_CARRIER_SIZE,
               "carrier scan stride");
_Static_assert(offsetof(struct platform_block, next) == GW_PLATFORM_BLOCK_NEXT,
               "carrier block ABI");

/* Immutable once a kernel signal can enter the wrapper. SDK mapping lifetime
 * covers old signal frames even after the recorded actions are restored. */
HIDDEN struct kernel_action gw_borrowed_platform_actions[65];
HIDDEN _Atomic(struct platform_block *) gw_borrowed_platform_blocks;
HIDDEN void gw_borrowed_platform_signal(int, void *, void *);

static pthread_mutex_t carrier_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t installed;
static int started, attempted;
static _Atomic int invalidated;

/* The assembly entry has restored the Host platform register and stack.
 * A fault inside the switch cannot be resumed by either domain's handler. */
HIDDEN int gw_borrowed_platform_fault(int number, siginfo_t *info,
                                      void *context, int origin) {
  if (!gw_signal_sync_fault(number, info->si_code)) {
    return 0;
  }
  if (origin == 1 && gw_host_fault_chain_claim(number, info, context)) {
    return 1;
  }
  gw_signal_default_fault(number);
}

HIDDEN int gw_borrowed_platform_error(void) {
  return atomic_load_explicit(&invalidated, memory_order_acquire);
}

HIDDEN const int *gw_borrowed_platform_error_ptr(void) {
  return (const int *)&invalidated;
}

static struct platform_carrier *find_carrier(uintptr_t tp) {
  for (struct platform_block *block = atomic_load(&gw_borrowed_platform_blocks);
       block;
       block = atomic_load_explicit(&block->next, memory_order_acquire)) {
    for (size_t i = 0; i < GW_PLATFORM_BLOCK_SIZE; i++) {
      uintptr_t active =
          atomic_load_explicit(&block->slots[i].tp, memory_order_acquire);
      if (active && (!tp || tp == active)) {
        return &block->slots[i];
      }
    }
  }
  return NULL;
}

/* Blocks stay mapped while old kernel signal frames can still scan them. */
static struct platform_carrier *reserve_carrier(void) {
  pthread_mutex_lock(&carrier_lock);
  _Atomic(struct platform_block *) *link = &gw_borrowed_platform_blocks;
  struct platform_block *block;
  while ((block = atomic_load_explicit(link, memory_order_relaxed))) {
    for (size_t i = 0; i < GW_PLATFORM_BLOCK_SIZE; i++) {
      if (!block->slots[i].reserved) {
        block->slots[i].reserved = 1;
        pthread_mutex_unlock(&carrier_lock);
        return &block->slots[i];
      }
    }
    link = &block->next;
  }

  block = calloc(1, sizeof *block);
  if (block) {
    block->slots[0].reserved = 1;
    atomic_store_explicit(link, block, memory_order_release);
  }
  pthread_mutex_unlock(&carrier_lock);
  return block ? &block->slots[0] : NULL;
}

static int action(int number, const struct kernel_action *set,
                  struct kernel_action *old) {
  return syscall(SYS_rt_sigaction, number, set, old, sizeof(uint64_t)) ? errno
                                                                       : 0;
}

static struct kernel_action wrapper(const struct kernel_action *saved) {
  /* Mask the assembly prefix. It restores the predecessor's own handler mask
   * before calling it. Keep the kernel's stack, restart and restorer flags.
   * https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c */
  struct kernel_action next = *saved;
  next.entry = (uintptr_t)gw_borrowed_platform_signal;
  next.flags |= SA_SIGINFO;
  next.mask = ~UNMASKABLE;
  return next;
}

static int same_action(const struct kernel_action *a,
                       const struct kernel_action *b) {
  return a->entry == b->entry && a->flags == b->flags && a->mask == b->mask &&
         (!(a->flags & GW_SA_RESTORER) || a->restorer == b->restorer);
}

HIDDEN int gw_borrowed_platform_restore(void) {
  if (find_carrier(0)) {
    return EBUSY;
  }

  int error = 0;
  for (int number = 1; number <= 64; ++number) {
    if (!(installed & SIGNAL_BIT(number))) {
      continue;
    }
    struct kernel_action actual;
    struct kernel_action saved = gw_borrowed_platform_actions[number];
    struct kernel_action ours = wrapper(&saved);
    if (action(number, NULL, &actual) || !same_action(&actual, &ours) ||
        action(number, &saved, NULL) || action(number, NULL, &actual) ||
        !same_action(&actual, &saved)) {
      error = EIO;
      continue;
    }
    installed &= ~SIGNAL_BIT(number);
  }

  started = 0;
  return error;
}

HIDDEN int gw_borrowed_platform_verify(void) {
  if (!started) {
    return EINVAL;
  }
  if (gw_borrowed_platform_error()) {
    return EOWNERDEAD;
  }
  for (int number = 1; number <= 64; ++number) {
    struct kernel_action actual;
    struct kernel_action expected = gw_borrowed_platform_actions[number];
    if (installed & SIGNAL_BIT(number)) {
      expected = wrapper(&expected);
    }
    int error = action(number, NULL, &actual);
    if (error) {
      atomic_store_explicit(&invalidated, 1, memory_order_release);
      return error;
    }
    if (!same_action(&actual, &expected)) {
      atomic_store_explicit(&invalidated, 1, memory_order_release);
      fprintf(stderr,
              "Borrowed carrier lost kernel signal %d "
              "(entry changed: %d, flags changed: %d, mask changed: %d)\n",
              number, actual.entry != expected.entry,
              actual.flags != expected.flags, actual.mask != expected.mask);
      return EOWNERDEAD;
    }
  }
  return 0;
}

HIDDEN int gw_borrowed_platform_install(void) {
  if (attempted) {
    return EALREADY;
  }

  for (int number = 1; number <= 64; ++number) {
    struct kernel_action *saved = &gw_borrowed_platform_actions[number];
    int error = action(number, NULL, saved);
    if (error || (saved->entry > 1 && (saved->flags & SA_RESETHAND))) {
      return error ? error : ENOTSUP;
    }
  }

  attempted = 1;
  int error = 0;
  for (int number = 1; number <= 64; ++number) {
    const struct kernel_action *saved = &gw_borrowed_platform_actions[number];
    if (saved->entry <= 1) {
      continue;
    }

    struct kernel_action next = wrapper(saved);
    error = action(number, &next, NULL);
    if (error) {
      break;
    }
    installed |= SIGNAL_BIT(number);
  }
  if (!error) {
    started = 1;
    error = gw_borrowed_platform_verify();
  }
  if (error && gw_borrowed_platform_restore()) {
    return EIO;
  }
  return error;
}

HIDDEN int gw_borrowed_platform_stack(struct gw_borrowed_host_stack *stack) {
  pthread_attr_t attributes;
  int error = pthread_getattr_np(pthread_self(), &attributes);
  if (error) {
    return error;
  }

  void *low;
  size_t size;
  error = pthread_attr_getstack(&attributes, &low, &size);
  pthread_attr_destroy(&attributes);
  if (error) {
    return error;
  }
  uintptr_t high = (uintptr_t)low + size;
  uintptr_t here = (uintptr_t)&attributes;
  if (here < (uintptr_t)low || here >= high) {
    return ENOTSUP;
  }

  stack_t alternate;
  if (sigaltstack(NULL, &alternate)) {
    return errno;
  }
  *stack = (struct gw_borrowed_host_stack){.low = (uintptr_t)low, .high = high};
  if (!(alternate.ss_flags & SS_DISABLE)) {
    stack->alternate_low = (uintptr_t)alternate.ss_sp;
    stack->alternate_high = stack->alternate_low + alternate.ss_size;
  }
  stack->carrier = reserve_carrier();
  if (!stack->carrier) {
    return ENOMEM;
  }
  stack->carrier->stack = *stack;
  return 0;
}

HIDDEN void gw_borrowed_platform_release(struct gw_borrowed_host_stack *stack) {
  if (stack->carrier) {
    pthread_mutex_lock(&carrier_lock);
    stack->carrier->host = NULL;
    stack->carrier->reserved = 0;
    pthread_mutex_unlock(&carrier_lock);
    stack->carrier = NULL;
  }
}

HIDDEN void gw_borrowed_platform_swap(
    struct domain *host, struct domain *guest,
    const struct gw_borrowed_host_stack *stack) {
  struct platform_carrier *carrier = stack->carrier;
  if (carrier->host != host) {
    carrier->host = host;
  }
  atomic_store_explicit(&carrier->tp, (uintptr_t)__builtin_thread_pointer(),
                        memory_order_release);

  domain_swap(host, guest);

  atomic_store_explicit(&carrier->tp, 0, memory_order_release);
}

HIDDEN uintptr_t *gw_borrowed_platform_tp_slot(
    struct domain *host, const struct gw_borrowed_host_stack *stack) {
  struct platform_carrier *carrier = stack->carrier;
  if (!carrier) {
    return NULL;
  }
  carrier->host = host;
  return (uintptr_t *)&carrier->tp;
}

HIDDEN uintptr_t gw_borrowed_platform_enter(
    struct domain *host, const struct gw_borrowed_host_stack *stack) {
  struct platform_carrier *carrier = stack->carrier;
  if (carrier->host != host) {
    carrier->host = host;
  }
  uintptr_t previous = atomic_load_explicit(&carrier->tp, memory_order_relaxed);
  if (!previous) {
    atomic_store_explicit(&carrier->tp, (uintptr_t)__builtin_thread_pointer(),
                          memory_order_release);
  }
  return previous;
}

HIDDEN void gw_borrowed_platform_leave(
    const struct gw_borrowed_host_stack *stack, uintptr_t previous) {
  if (!previous) {
    atomic_store_explicit(&stack->carrier->tp, 0, memory_order_release);
  }
}

HIDDEN int gw_borrowed_platform_signal_x18(uintptr_t *saved) {
  struct platform_carrier *carrier =
      find_carrier((uintptr_t)__builtin_thread_pointer());
  if (!saved || !carrier) {
    return ENOENT;
  }

  *saved = carrier->host->saved[12];
  return 0;
}
