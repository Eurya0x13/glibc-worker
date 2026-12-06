#define _GNU_SOURCE
#include "borrowed_carrier.h"
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <stdlib.h>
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
  int (*discard)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_discard");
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
  if (!alloc || !bind || !discard || !ticket || !prepare || !result.reap ||
      !result.enter || !result.leave || !result.finish || !result.self ||
      !result.errno_slot) {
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
  if (!error) {
    result.tp = (uintptr_t)tp;
    error = bind(physical, result.token, tid);
    if (error && discard(result.token)) {
      *carrier = result;
      return EOWNERDEAD;
    }
  }
  if (error) {
    result.token = NULL;
    if (munmap(result.storage, stack_size)) {
      *carrier = result;
      return EOWNERDEAD;
    }
    return error;
  }

  result.ticket = ticket(result.token);
  for (size_t i = 0; i < count && !error; ++i) {
    error = prepare(physical, modules[i]);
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

static int collect_tls_id(struct dl_phdr_info *info, size_t size,
                          void *opaque) {
  (void)size;
  if (!info->dlpi_tls_modid) {
    return 0;
  }

  struct gw_borrowed_tls_snapshot *set = opaque;
  if (set->count == set->capacity) {
    if (set->capacity > SIZE_MAX / 2 / sizeof *set->ids) {
      return ENOMEM;
    }
    size_t capacity = set->capacity ? set->capacity * 2 : 16;
    size_t *ids = realloc(set->ids, capacity * sizeof *ids);
    if (!ids) {
      return ENOMEM;
    }
    set->ids = ids;
    set->capacity = capacity;
  }
  set->ids[set->count++] = info->dlpi_tls_modid;
  return 0;
}

int gw_borrowed_tls_collect(struct gw_borrowed_tls_snapshot *set) {
  set->count = 0;
  set->prepare = dlsym(RTLD_DEFAULT, "__gw_trial_tls_prepare");
  set->check = dlsym(RTLD_DEFAULT, "__gw_trial_tls_check");
  if (!set->prepare) {
    return ENOSYS;
  }

  /* The iterator holds the loader map lock. Snapshot once before acquiring
     any of the separate TLS locks in the per-carrier update. */
  return dl_iterate_phdr(collect_tls_id, set);
}

int gw_borrowed_tls_apply(const struct gw_borrowed_tls_snapshot *set,
                          const struct gw_borrowed_carrier *carrier,
                          uintptr_t physical, int initialized) {
  if (!carrier || !carrier->token || !carrier->ticket || !physical) {
    return EINVAL;
  }

  /* The probe compares this lease's DTV generation with the GNU loader's
     live generation. An initialized lease already has every slot in the
     unchanged generation prepared. Never use this shortcut for a new lease. */
  if (initialized && set->count && set->check &&
      !set->check(physical, set->ids[0])) {
    return 0;
  }

  int error = 0;
  for (size_t i = 0; !error && i < set->count; i++) {
    error = set->prepare(physical, set->ids[i]);
  }
  return error;
}

void gw_borrowed_tls_dispose(struct gw_borrowed_tls_snapshot *set) {
  free(set->ids);
  *set = (struct gw_borrowed_tls_snapshot){0};
}

int gw_borrowed_carrier_refresh(const struct gw_borrowed_carrier *carrier,
                                uintptr_t physical) {
  struct gw_borrowed_tls_snapshot set = {0};
  int error = gw_borrowed_tls_collect(&set);
  if (!error) {
    error = gw_borrowed_tls_apply(&set, carrier, physical, 0);
  }
  gw_borrowed_tls_dispose(&set);
  return error;
}
