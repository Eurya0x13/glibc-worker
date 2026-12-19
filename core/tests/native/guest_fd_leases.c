#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "guest-fd-lease.h"

static struct gw_signal_targets registry;
static struct gw_signal_target target = {.registry = &registry};
static struct gw_signal_target other = {.registry = &registry};
static struct gw_guest_fd_lease *borrowed;
static int use_borrowed, live_maps, fail_allocation, stage;
static int outer, inner;
static const void *scope = &outer;
static uintptr_t retired[16];
static unsigned retired_count;

void *__real_mmap(void *, size_t, int, int, int, off_t);
int __real_munmap(void *, size_t);

void *__wrap_mmap(void *address, size_t size, int protection, int flags, int fd,
                  off_t offset) {
  if (fail_allocation) {
    errno = ENOMEM;
    return MAP_FAILED;
  }
  void *mapped = __real_mmap(address, size, protection, flags, fd, offset);
  if (mapped != MAP_FAILED) {
    live_maps++;
  }
  return mapped;
}

int __wrap_munmap(void *address, size_t size) {
  int status = __real_munmap(address, size);
  assert(!status && live_maps > 0);
  live_maps--;
  return status;
}

struct gw_guest_fd_lease **gw_borrowed_fd_lease_slot(void) {
  return use_borrowed ? &borrowed : NULL;
}

const void *gw_guest_fd_scope(void) {
  return scope;
}

void gw_guest_fds_lock(void) {
  assert(stage++ == 1);
}

void gw_guest_fds_unlock(void) {
  assert(stage++ == 5);
  errno = ERANGE;
}

int gw_guest_signalfd_reap(void) {
  assert(stage++ == 2);
  return 1;
}

int gw_guest_epoll_reap(void) {
  assert(stage++ == 3);
  return 0;
}

int gw_signal_targets_wake_waiters(struct gw_signal_targets *targets) {
  assert(targets == &registry && stage++ == 4);
  return 0;
}

int gw_signal_target_poll_arm(struct gw_signal_target *unused,
                              struct gw_signal_poll_sample *sample, int *wake) {
  (void)unused;
  (void)sample;
  (void)wake;
  return ENOTSUP;
}

void gw_signal_target_poll_disarm(struct gw_signal_target *receiver) {
  sigset_t mask;
  assert(!sigprocmask(SIG_SETMASK, NULL, &mask));
  assert(sigismember(&mask, SIGUSR1) == 1);
  assert(receiver == &target && stage++ == 0);
}

static void record_retirement(struct gw_guest_fd_lease *lease) {
  assert(retired_count < sizeof retired / sizeof retired[0]);
  assert(!use_borrowed || borrowed != lease);
  if (lease->fd >= 0) {
    assert(stage++ == 6 && fcntl(lease->fd, F_GETFD) == -1 && errno == EBADF);
    assert(!memcmp(lease->storage, "kept", 5));
  }
  retired[retired_count++] = lease->stack;
}

static struct gw_guest_fd_lease *storage_loan(struct gw_signal_target *receiver,
                                              uintptr_t stack) {
  struct gw_guest_fd_lease *lease = NULL;
  assert(!gw_guest_fd_lease_open(&lease, receiver, -1, stack));
  assert(lease->scope == scope);
  lease->retire = record_retirement;
  return lease;
}

static void descriptor_and_storage(void) {
  struct gw_guest_fd_lease *lease = NULL;
  int endpoints[2];
  assert(!pipe(endpoints));
  int held = gw_guest_fd_lease_open(&lease, &target, endpoints[0], 41);
  assert(held >= 0 && held != endpoints[0] && lease->fd == held);
  assert(fcntl(held, F_GETFD) == FD_CLOEXEC);
  assert(!close(endpoints[0]));
  assert(write(endpoints[1], "X", 1) == 1);
  char value = 0;
  assert(read(held, &value, 1) == 1 && value == 'X');

  void *first = gw_guest_fd_lease_reserve(lease, 5);
  assert(first && !live_maps);
  memcpy(first, "kept", 5);
  fail_allocation = 1;
  size_t capacity = 4096 - sizeof(*lease);
  assert(gw_guest_fd_lease_reserve(lease, capacity) == first);
  assert(!gw_guest_fd_lease_reserve(lease, capacity + 1) && errno == ENOMEM);
  assert(lease->storage == first && lease->size == capacity);
  fail_allocation = 0;
  void *grown = gw_guest_fd_lease_reserve(lease, capacity + 1);
  assert(grown && !memcmp(grown, "kept", 5) && lease->size == capacity + 1 &&
         live_maps == 1);

  lease->retire = record_retirement;
  lease->subscribed = 1;
  errno = EDOM;
  gw_guest_fd_lease_drop(&lease);
  assert(errno == EDOM && !lease && stage == 7 && !live_maps);
  assert(retired_count == 1 && retired[0] == 41);
  assert(!close(endpoints[1]));
  assert(gw_guest_fd_lease_open(&lease, &target, held, 42) == -EBADF);
  assert(!lease && !live_maps);
}

/* Force the inline slots, then a failed and a successful fallback. A
 * duplicate failure and a nonlocal unwind must also release their slots. */
static void check_reuse(void) {
  struct gw_guest_fd_lease *loans[5] = {0};
  fail_allocation = 1;
  for (int i = 0; i < 4; ++i) {
    assert(!gw_guest_fd_lease_open(&loans[i], &target, -1, i));
    unsigned char *data = gw_guest_fd_lease_reserve(loans[i], 256);
    assert(data);
    for (int j = 0; j < 256; ++j) {
      assert(!data[j]);
    }
    memset(data, i + 1, 256);
  }
  assert(gw_guest_fd_lease_open(&loans[4], &target, -1, 4) == -ENOMEM);
  assert(!loans[4] && !live_maps);
  fail_allocation = 0;
  assert(!gw_guest_fd_lease_open(&loans[4], &target, -1, 4));
  assert(live_maps == 1);
  for (int i = 0; i < 4; ++i) {
    unsigned char *data = loans[i]->storage;
    assert(data[0] == i + 1 && data[255] == i + 1);
    gw_guest_fd_lease_drop(&loans[i]);
  }
  gw_guest_fd_lease_drop(&loans[4]);
  assert(!live_maps);
}

static pthread_barrier_t gate;

static void *hold_slot(void *context) {
  unsigned char value = *(unsigned char *)context;
  for (int i = 0; i < 128; ++i) {
    struct gw_guest_fd_lease *loan = NULL;
    assert(!gw_guest_fd_lease_open(&loan, &target, -1, i));
    unsigned char *data = gw_guest_fd_lease_reserve(loan, 4000);
    assert(data && !data[0] && !data[3999]);
    memset(data, value, 4000);
    pthread_barrier_wait(&gate);
    for (int j = 0; j < 4000; ++j) {
      assert(data[j] == value);
    }
    gw_guest_fd_lease_drop(&loan);
    pthread_barrier_wait(&gate);
  }
  return NULL;
}

static void check_concurrent(void) {
  unsigned char values[] = {1, 2, 3, 4};
  pthread_t threads[4];
  fail_allocation = 1;
  assert(!pthread_barrier_init(&gate, NULL, 4));
  for (int i = 0; i < 4; ++i) {
    assert(!pthread_create(&threads[i], NULL, hold_slot, &values[i]));
  }
  for (int i = 0; i < 4; ++i) {
    assert(!pthread_join(threads[i], NULL));
  }
  assert(!pthread_barrier_destroy(&gate));
  fail_allocation = 0;
}

static void scoped_retirement(void) {
  use_borrowed = 1;
  storage_loan(&target, 0x7000);
  storage_loan(&target, 0x5000);
  storage_loan(&target, 0x9000);
  scope = &inner;
  storage_loan(&other, 0x4000);
  scope = &outer;

  gw_guest_fd_lease_unwind(0x6000, 0x8000);
  assert(retired_count == 3 && retired[1] == 0x9000 && retired[2] == 0x5000);
  assert(borrowed && borrowed->stack == 0x4000);

  struct gw_guest_fd_lease *unavailable = borrowed;
  use_borrowed = 0;
  gw_guest_fd_lease_drop(&unavailable);
  assert(!unavailable && retired_count == 3);
  use_borrowed = 1;

  storage_loan(&target, 0x9800);
  storage_loan(&target, 0x9100);
  gw_guest_fd_lease_context(0x9800, 0x9000, 0x1000);
  assert(retired_count == 4 && retired[3] == 0x9100);
  gw_guest_fd_lease_end(&inner);
  assert(retired_count == 5 && retired[4] == 0x4000);
  gw_guest_fd_lease_finish(&target);
  assert(retired_count == 7 && retired[5] == 0x9800 && retired[6] == 0x7000);
  assert(!borrowed && !live_maps);
}

int main(void) {
  descriptor_and_storage();
  check_reuse();
  check_concurrent();
  scoped_retirement();
  check_reuse();
  puts("{\"result\":\"PASS\",\"fd_lease_retirements\":7}");
}
