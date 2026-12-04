#define _GNU_SOURCE
#include "carrier-lifecycle.h"
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

static int command(struct catalog_carrier *trial, enum catalog_command op) {
  atomic_store(&trial->reply, 0);
  atomic_store(&trial->command, op);
  for (unsigned i = 0; i < 8000; ++i) {
    int reply = atomic_load(&trial->reply);
    if (reply) {
      return reply == 1 ? 0 : -reply;
    }
    usleep(1000);
  }
  return ETIMEDOUT;
}

static void *attempt_close(void *opaque) {
  struct catalog_carrier *trial = opaque;
  if (gw_borrowed_carrier_retire(&trial->lease) != ESRCH ||
      command(trial, RELEASE) != EBUSY) {
    return trial;
  }
  return NULL;
}

static int exercise(struct catalog_carrier *trial,
                    struct gw_borrowed_carrier *previous) {
  int error = command(trial, ADMIT);
  if (error) {
    return error;
  }

  struct gw_borrowed_carrier *lease = &trial->lease;
  errno = ERANGE;
  if (lease->ticket <= previous->ticket ||
      (previous->ticket &&
       previous->enter(previous->token, previous->ticket) != ESRCH) ||
      lease->enter(lease->token, lease->ticket) ||
      lease->self() != (uintptr_t)lease->token ||
      lease->errno_slot() == &errno ||
      gw_borrowed_carrier_retire(lease) != EBUSY ||
      trial->setspecific(trial->key, trial) || errno != ERANGE) {
    return EPROTO;
  }

  pthread_t closer;
  void *close_error;
  if (pthread_create(&closer, NULL, attempt_close, trial) ||
      pthread_join(closer, &close_error) || close_error) {
    return EPROTO;
  }

  errno = ERANGE;
  int valid = trial->library
                  ? trial->compress_bound(NULL, NULL, 4096) == 4174
                  : trial->hash("abc", 3, 0) == UINT64_C(0x44bc2cf5ad770999);
  struct gw_borrowed_carrier retired = *lease;
  int destructors = atomic_load(&trial->destructors);
  if (!valid || lease->leave(lease->token, lease->ticket) ||
      gw_borrowed_carrier_retire(lease) ||
      retired.enter(retired.token, retired.ticket) != ESRCH ||
      atomic_load(&trial->destructors) != destructors + 1 || errno != ERANGE) {
    return EPROTO;
  }

  error = command(trial, RELEASE);
  if (error || lease->token || lease->storage ||
      retired.enter(retired.token, retired.ticket) != ESRCH) {
    return error ? error : EPROTO;
  }
  *previous = retired;
  return 0;
}

int catalog_carrier_host(struct catalog_carrier *trial) {
  trial->physical = (uintptr_t)__builtin_thread_pointer();
  trial->tid = gettid();
  pthread_t self = pthread_self();
  struct gw_borrowed_carrier previous = {0};
  for (unsigned cycle = 0; cycle < 4; ++cycle) {
    trial->library = cycle % 2;
    int error = exercise(trial, &previous);
    if (error || trial->physical != (uintptr_t)__builtin_thread_pointer() ||
        trial->tid != gettid() || pthread_self() != self) {
      fprintf(stderr, "carrier cycle %u failed (%d, errno %d)\n", cycle, error,
              errno);
      return 0;
    }
  }

  printf(
      "CARRIER_RESTART libraries=lz4,zstd cycles=4 destructors=%d "
      "concurrent_close_busy=4\n",
      atomic_load(&trial->destructors));
  return atomic_load(&trial->destructors) == 4;
}
