#define _GNU_SOURCE
#include "host_fault_chain.h"
#include "signal-contract-internal.h"
#include "signal-stack.h"
#include "../bootstrap/raw_syscall.h"
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2 && ATOMIC_INT_LOCK_FREE == 2,
               "signal entry must use lock-free atomics");

#define GW_SA_RESTORER 0x04000000UL

struct kernel_sigaction {
  uintptr_t handler, flags, restorer;
  uint64_t mask;
};

struct gw_host_fault_route {
  struct gw_host_fault_route_config config;
  _Atomic unsigned active;
  uintptr_t tp;
  int number, tid, revoked;
};

struct routes {
  struct routes *retired_next;
  size_t count;
  struct gw_host_fault_route *items[];
};

struct chain {
  struct sigaction previous;
  struct kernel_sigaction kernel_before;
  _Atomic(struct routes *) current;
  _Atomic unsigned selectors;
  _Atomic int entry_ready;
  struct routes *retired;
  size_t live;
  int installed, closed;
};

/* Linux LP64 signals. The Host/VM may retain the entry after close. */
static struct chain chains[65];
static pthread_mutex_t writer = PTHREAD_MUTEX_INITIALIZER;

static size_t lower_bound(const struct routes *table, int tid) {
  size_t first = 0, end = table ? table->count : 0;

  while (first < end) {
    size_t middle = first + (end - first) / 2;
    if (table->items[middle]->tid < tid) {
      first = middle + 1;
    } else {
      end = middle;
    }
  }

  return first;
}

__attribute__((no_stack_protector)) static struct gw_host_fault_route *
select_route(struct chain *chain, const ucontext_t *frame) {
  int tid = (int)gw_raw3(SYS_gettid, 0, 0, 0);
  uintptr_t pc = gw_signal_interrupted_pc(frame);
  uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
  struct gw_host_fault_route *selected = NULL;

  /* One sequentially consistent handoff: any selector that read the old
   * table must publish its route pin before leaving the selection interval.
   * A selector starting after a writer sees zero can only read the new table.
   */
  atomic_fetch_add(&chain->selectors, 1);
  const struct routes *table = atomic_load(&chain->current);
  size_t i = lower_bound(table, tid);
  if (table && i < table->count) {
    struct gw_host_fault_route *route = table->items[i];
    if (route->tid == tid && route->tp == tp && pc >= route->config.begin &&
        pc < route->config.end) {
      atomic_fetch_add(&route->active, 1);
      selected = route;
    }
  }
  atomic_fetch_sub(&chain->selectors, 1);
  return selected;
}

static void forward(int number, siginfo_t *info, void *frame,
                    const struct sigaction *previous) {
  if (previous->sa_handler == SIG_IGN && info->si_code <= 0) {
    return;
  }

  if (previous->sa_handler == SIG_DFL || previous->sa_handler == SIG_IGN) {
    const struct sigaction reset = {.sa_handler = SIG_DFL};
    if (sigaction(number, &reset, NULL)) {
      _exit(125);
    }
    /* The synchronous fault repeats at its original instruction. */
    if (info->si_code <= 0 && gw_raw3(SYS_tgkill, gw_raw3(SYS_getpid, 0, 0, 0),
                                      gw_raw3(SYS_gettid, 0, 0, 0), number)) {
      _exit(125);
    }
  } else if (previous->sa_flags & SA_SIGINFO) {
    previous->sa_sigaction(number, info, frame);
  } else {
    previous->sa_handler(number);
  }
}

int gw_host_fault_chain_claim(int number, siginfo_t *info, void *frame) {
  if (!gw_signal_sync_fault(number, info->si_code) ||
      !atomic_load_explicit(&chains[number].entry_ready,
                            memory_order_acquire)) {
    return 0;
  }

  struct gw_host_fault_route *route = select_route(&chains[number], frame);
  if (!route) {
    return 0;
  }

  int saved = errno;
  int handled =
      route->config.dispatch(number, info, frame, route->config.context);
  errno = saved;
  atomic_fetch_sub(&route->active, 1);
  return handled;
}

__attribute__((no_stack_protector)) static void entry(int number,
                                                      siginfo_t *info,
                                                      void *frame) {
  if (!gw_signal_fault_number(number) ||
      !atomic_load_explicit(&chains[number].entry_ready,
                            memory_order_acquire)) {
    _exit(125);
  }

  if (!gw_host_fault_chain_claim(number, info, frame)) {
    forward(number, info, frame, &chains[number].previous);
  }
}

static int kernel_action(int number, struct kernel_sigaction *action) {
  return syscall(SYS_rt_sigaction, number, NULL, action, sizeof action->mask)
             ? errno
             : 0;
}

static int same_kernel_action(const struct kernel_sigaction *a,
                              const struct kernel_sigaction *b) {
  /* AArch64 glibc leaves the restorer slot unspecified without SA_RESTORER.
   * https://github.com/bminor/glibc/blob/glibc-2.39/sysdeps/unix/sysv/linux/aarch64/libc_sigaction.c
   */
  return a->handler == b->handler && a->flags == b->flags &&
         a->mask == b->mask &&
         (!(a->flags & GW_SA_RESTORER) || a->restorer == b->restorer);
}

static int restore(int number, const struct chain *chain) {
  if (sigaction(number, &chain->previous, NULL)) {
    return errno;
  }

  struct kernel_sigaction current;
  int error = kernel_action(number, &current);
  if (error) {
    return error;
  }

  /* A native libc may normalize restorer flags on default or ignored
   * dispositions. An actual handler (including an outer ART action) must
   * retain its full native action. */
  if (current.handler != chain->kernel_before.handler ||
      (current.handler > 1 &&
       !same_kernel_action(&current, &chain->kernel_before))) {
    return EPROTO;
  }
  return 0;
}

static int verify_entry(int number, const struct chain *chain) {
  struct sigaction current;
  if (sigaction(number, NULL, &current)) {
    return errno;
  }
  if (!(current.sa_flags & SA_SIGINFO) || current.sa_sigaction != entry) {
    return ENOTSUP;
  }

  struct kernel_sigaction native;
  int error = kernel_action(number, &native);
  if (error) {
    return error;
  }

  if (chain->kernel_before.handler == (uintptr_t)chain->previous.sa_sigaction) {
    return native.handler == (uintptr_t)entry ? 0 : ENOTSUP;
  }
  return same_kernel_action(&native, &chain->kernel_before) ? 0 : ENOTSUP;
}

static int install(int number, struct chain *chain) {
  if (chain->installed) {
    return EALREADY;
  }
  int error = kernel_action(number, &chain->kernel_before);
  if (error || sigaction(number, NULL, &chain->previous)) {
    return error ? error : errno;
  }
  if (chain->previous.sa_flags & SA_RESETHAND) {
    return ENOTSUP;
  }

  struct sigaction action = chain->previous;
  action.sa_flags |= SA_SIGINFO;
  action.sa_sigaction = entry;
  atomic_store_explicit(&chain->entry_ready, 1, memory_order_release);
  if (sigaction(number, &action, NULL)) {
    int install_error = errno;
    /* The failed registration did not publish this entry. */
    atomic_store_explicit(&chain->entry_ready, 0, memory_order_release);
    return install_error;
  }

  chain->installed = 1;
  error = verify_entry(number, chain);
  if (!error) {
    return 0;
  }

  chain->closed = 1;
  return restore(number, chain) ? EIO : error;
}

int gw_host_fault_chain_install(int number) {
  if (!gw_signal_fault_number(number)) {
    return EINVAL;
  }

  pthread_mutex_lock(&writer);
  int error = install(number, &chains[number]);
  pthread_mutex_unlock(&writer);
  return error;
}

static void reap_tables(struct chain *chain) {
  while (chain->retired) {
    struct routes *next = chain->retired->retired_next;
    free(chain->retired);
    chain->retired = next;
  }
}

static int update(struct chain *chain, struct gw_host_fault_route *route,
                  int remove) {
  struct routes *old = atomic_load(&chain->current);
  size_t old_count = old ? old->count : 0;
  size_t i = lower_bound(old, route->tid);
  int found = i < old_count && old->items[i]->tid == route->tid;
  if (remove ? !found || old->items[i] != route : found) {
    return remove ? ESRCH : EEXIST;
  }

  size_t count = remove ? old_count - 1 : old_count + 1;
  struct routes *table = NULL;
  if (count) {
    if (count > (SIZE_MAX - sizeof *table) / sizeof *table->items) {
      return EOVERFLOW;
    }
    table = malloc(sizeof *table + count * sizeof *table->items);
    if (!table) {
      return ENOMEM;
    }
    table->count = count;
    if (i) {
      memcpy(table->items, old->items, i * sizeof *table->items);
    }
    if (!remove) {
      table->items[i] = route;
    }
    size_t source = i + (size_t)remove;
    size_t dest = i + (size_t)!remove;
    if (source < old_count) {
      memcpy(table->items + dest, old->items + source,
             (old_count - source) * sizeof *table->items);
    }
  }

  atomic_store(&chain->current, table);
  if (old) {
    old->retired_next = chain->retired;
    chain->retired = old;
  }
  if (!atomic_load(&chain->selectors)) {
    reap_tables(chain);
  }
  return 0;
}

int gw_host_fault_chain_publish(int number,
                                const struct gw_host_fault_route_config *config,
                                struct gw_host_fault_route **out) {
  if (!gw_signal_fault_number(number) || !out || !config || !config->dispatch ||
      !config->begin || config->begin >= config->end) {
    return EINVAL;
  }

  struct gw_host_fault_route *route = malloc(sizeof *route);
  if (!route) {
    return ENOMEM;
  }
  *route =
      (struct gw_host_fault_route){.config = *config,
                                   .number = number,
                                   .tid = (int)gw_raw3(SYS_gettid, 0, 0, 0),
                                   .tp = (uintptr_t)__builtin_thread_pointer()};
  atomic_init(&route->active, 0);

  struct chain *chain = &chains[number];
  pthread_mutex_lock(&writer);
  int error =
      (!chain->installed || chain->closed) ? ENOTSUP : update(chain, route, 0);
  if (!error) {
    ++chain->live;
    *out = route;
  }
  pthread_mutex_unlock(&writer);
  if (error) {
    free(route);
  }
  return error;
}

int gw_host_fault_chain_retire(struct gw_host_fault_route *route) {
  if (!route) {
    return EINVAL;
  }

  struct chain *chain = &chains[route->number];
  pthread_mutex_lock(&writer);
  int error = 0;
  if (!route->revoked) {
    error = update(chain, route, 1);
    route->revoked = !error;
  }
  if (!error) {
    if (atomic_load(&chain->selectors) || atomic_load(&route->active)) {
      error = EBUSY;
    } else {
      reap_tables(chain);
      --chain->live;
    }
  }
  pthread_mutex_unlock(&writer);
  if (!error) {
    free(route);
  }
  return error;
}

int gw_host_fault_chain_close(int number, int *retained) {
  if (!gw_signal_fault_number(number) || !retained) {
    return EINVAL;
  }

  struct chain *chain = &chains[number];
  pthread_mutex_lock(&writer);
  int error = 0;
  if (!chain->installed || chain->closed) {
    error = ENOENT;
  } else if (chain->live || atomic_load(&chain->selectors)) {
    error = EBUSY;
  } else {
    struct sigaction current;
    if (sigaction(number, NULL, &current)) {
      error = errno;
    } else {
      int owned =
          (current.sa_flags & SA_SIGINFO) && current.sa_sigaction == entry;
      error = owned ? restore(number, chain) : 0;
      if (!error) {
        *retained = !owned;
        chain->closed = 1;
        reap_tables(chain);
      }
    }
  }
  pthread_mutex_unlock(&writer);
  return error;
}
