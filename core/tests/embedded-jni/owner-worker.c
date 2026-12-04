#define _GNU_SOURCE
#include "owner-worker.h"
#include "signals/carrier-signals.h"
#include "thread-create.h"
#include <dlfcn.h>
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

struct worker_pin {
  uint64_t module;
  struct gw_signal_target *signal_target;
  _Atomic unsigned references;
};

static struct session *shared;
static _Thread_local uint64_t current_module;

void owner_worker_scope(uint64_t module) {
  current_module = module;
}

/* The GNU side never invokes bionic code with GNU TP installed. The broker
 * services this mailbox on a bionic pthread. The stack request remains live
 * until that thread acknowledges it, even when an outer command times out. */
static int transfer_pin(uint64_t module, int release) {
  struct worker_pin_request request = {.module = module, .release = release};
  struct worker_pin_request *empty = NULL;
  while (!atomic_compare_exchange_weak(&shared->worker_pin, &empty, &request)) {
    empty = NULL;
    usleep(1000);
  }

  int reply;
  while (!(reply = atomic_load(&request.reply))) {
    usleep(1000);
  }
  return reply > 0 ? 0 : -reply;
}

static int prepare(void *thread, uint64_t mask, uint64_t native,
                   void **cookie) {
  (void)native;
  *cookie = NULL;
  if (!current_module) {
    return 0;
  }

  struct worker_pin *pin = malloc(sizeof *pin);
  if (!pin) {
    return ENOMEM;
  }
  pin->module = current_module;
  atomic_init(&pin->references, 2);
  int error = transfer_pin(pin->module, 0);
  if (error) {
    free(pin);
    return error;
  }
  pin->signal_target = NULL;
  if (shared->worker.async_signal) {
    error =
        gw_borrowed_worker_signal_prepare(thread, mask, &pin->signal_target);
    if (error) {
      transfer_pin(pin->module, 1);
      free(pin);
      return error;
    }
  }
  *cookie = pin;
  return 0;
}

static void drop(struct worker_pin *pin, unsigned count) {
  if (atomic_fetch_sub(&pin->references, count) == count) {
    transfer_pin(pin->module, 1);
    free(pin);
  }
}

static void complete(void *cookie, int tid, int error) {
  (void)tid;
  if (cookie) {
    struct worker_pin *pin = cookie;
    if (pin->signal_target) {
      gw_borrowed_worker_signal_complete(pin->signal_target, error);
    }
    /* NPTL skips application entry and exit hooks on a failed clone or
     * failed scheduling setup. The parent owns both references then. */
    drop(pin, error ? 2 : 1);
  }
}

static void enter(void *cookie) {
  struct worker_pin *pin = cookie;
  if (pin) {
    owner_worker_scope(pin->module);
    if (pin->signal_target) {
      gw_borrowed_worker_signal_enter(pin->signal_target);
    }
  }
}

static void leave(void *cookie) {
  struct worker_pin *pin = cookie;
  if (pin) {
    /* NPTL calls this after TLS and key destructors, with signals blocked. */
    if (pin->signal_target) {
      gw_borrowed_worker_signal_leave(pin->signal_target);
    }
    owner_worker_scope(0);
    drop(pin, 1);
  }
}

static int guard_winch(int signal, const void *act, void *old, int *handled) {
  (void)act;
  (void)old;
  *handled = signal == SIGWINCH;
  if (*handled) {
    errno = EBUSY;
    return -1;
  }
  return 0;
}

int owner_worker_hooks(struct session *p) {
  int (*hook)(unsigned, const struct gw_libc_thread_create_hook *) =
      dlsym(RTLD_DEFAULT, "__gw_domain_thread_create_hook");
  int (*action)(int (*)(int, const void *, void *, int *)) =
      dlsym(RTLD_DEFAULT, "__gw_domain_sigaction_hook");
  if (!hook || !action) {
    return ENOSYS;
  }

  shared = p;
  const struct gw_libc_thread_create_hook callbacks = {.size = sizeof callbacks,
                                                       .prepare = prepare,
                                                       .complete = complete,
                                                       .enter = enter,
                                                       .leave = leave};
  int error = hook(1, &callbacks);
  if (error) {
    return error;
  }
  return p->worker.async_signal ? embedded_signals_start()
                                : action(guard_winch);
}
