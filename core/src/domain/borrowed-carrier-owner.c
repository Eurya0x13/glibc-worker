#define _GNU_SOURCE
#include "borrowed_carrier.h"
#include <dlfcn.h>
#include <errno.h>
#include <sys/mman.h>

int gw_borrowed_carrier_admit(struct gw_borrowed_carrier *carrier,
                              uintptr_t physical, int tid,
                              const size_t *modules, size_t count,
                              size_t stack_size) {
  if (!carrier || !physical || tid <= 0 || (count && !modules) ||
      stack_size < 65536) {
    return EINVAL;
  }
  if (carrier->storage) {
    return EBUSY;
  }
  for (size_t i = 0; i < count; ++i) {
    if (!modules[i]) {
      return EINVAL;
    }
  }

  int (*alloc)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  uint64_t (*ticket)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  int (*prepare)(uintptr_t, size_t) =
      dlsym(RTLD_DEFAULT, "__gw_trial_tls_prepare");
  struct gw_borrowed_carrier result = {
      .enter = dlsym(RTLD_DEFAULT, "__gw_trial_enter"),
      .leave = dlsym(RTLD_DEFAULT, "__gw_trial_leave"),
      .finish = dlsym(RTLD_DEFAULT, "__gw_trial_finish"),
      .detach = dlsym(RTLD_DEFAULT, "__gw_trial_detach"),
      .reap = dlsym(RTLD_DEFAULT, "__gw_trial_reap"),
      .self = dlsym(RTLD_DEFAULT, "pthread_self"),
      .errno_slot = dlsym(RTLD_DEFAULT, "__errno_location"),
  };
  if (!alloc || !bind || !ticket || !prepare || !result.reap || !result.enter ||
      !result.leave || !result.finish || !result.self || !result.errno_slot) {
    return ENOSYS;
  }

  result.errno_offset =
      (uintptr_t)result.errno_slot() - (uintptr_t)__builtin_thread_pointer();
  result.storage = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (result.storage == MAP_FAILED) {
    return errno;
  }
  result.size = stack_size;
  void *tp, *top;
  int error = alloc(result.storage, stack_size, &result.token, &tp, &top);
  if (error) {
    if (munmap(result.storage, stack_size)) {
      *carrier = result;
      return EOWNERDEAD;
    }
    return error;
  }

  result.tp = (uintptr_t)tp;
  error = bind(physical, result.token, tid);
  if (!error) {
    result.ticket = ticket(result.token);
    for (size_t i = 0; i < count && !error; ++i) {
      error = prepare(physical, modules[i]);
    }
  }
  *carrier = result;
  return error || !result.ticket || result.tp == physical ? EOWNERDEAD : 0;
}

int gw_borrowed_carrier_release(struct gw_borrowed_carrier *carrier) {
  if (!carrier) {
    return EINVAL;
  }
  if (!carrier->storage) {
    return ESRCH;
  }
  if (carrier->token) {
    if (!carrier->ticket || !carrier->reap) {
      return EOWNERDEAD;
    }
    int error = carrier->reap(carrier->token, carrier->ticket);
    if (error) {
      return error;
    }
    carrier->token = NULL;
  }
  if (munmap(carrier->storage, carrier->size)) {
    return errno;
  }
  *carrier = (struct gw_borrowed_carrier){0};
  return 0;
}
