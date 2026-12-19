#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include "guest-epoll.h"
#include "guest-epoll-registry.h"
#include "guest-fd-state.h"
#include "nonlocal-mask.h"

static struct gw_guest_fd_state state = {
    .writer = ATOMIC_FLAG_INIT,
    .monitor = -1,
    .epoll_label = INT64_C(0x4757000000000000)};
static struct gw_signal_targets targets;
static int signal_fd = -1, active, locked, reject_watch_map;
static const uint64_t cookie = 71, mask = 0x200;

void *__real_mmap(void *, size_t, int, int, int, off_t);

void *__wrap_mmap(void *at, size_t size, int protection, int flags, int fd,
                  off_t offset) {
  if (reject_watch_map && size == 8 * sizeof(struct epoll_source)) {
    errno = ENOMEM;
    return MAP_FAILED;
  }
  return __real_mmap(at, size, protection, flags, fd, offset);
}

struct gw_guest_fd_state *gw_guest_fds_state(void) {
  return &state;
}

void gw_guest_fds_lock(void) {
  assert(!locked++);
}

void gw_guest_fds_unlock(void) {
  assert(locked-- == 1);
}

int gw_guest_signalfd_reap(void) {
  return 0;
}

uint64_t gw_guest_signalfd_cookie(int fd) {
  return active && fd == signal_fd ? cookie : 0;
}

int gw_guest_signalfd_mask(uint64_t identity, uint64_t *out) {
  assert(locked);
  if (!active || identity != cookie) {
    return 0;
  }
  *out = mask;
  return 1;
}

int gw_guest_signalfd_native(uint64_t identity) {
  assert(identity == cookie && active);
  return signal_fd;
}

int gw_signal_targets_wake_waiters(struct gw_signal_targets *registry) {
  assert(locked && registry == &targets);
  return 0;
}

int gw_signal_user_copy_in_blocked(void *out, const void *in, size_t size) {
  assert(locked);
  if (!in) {
    return EFAULT;
  }
  memcpy(out, in, size);
  return 0;
}

int gw_signal_user_copy_out_blocked(void *out, const void *in, size_t size) {
  return gw_signal_user_copy_in_blocked(out, in, size);
}

static void check_events(int fd, struct gw_signal_poll_sample *sample,
                         uint32_t events, uint64_t data) {
  struct epoll_event event;
  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  /* Peeking twice must neither consume an edge nor arm a one-shot. */
  assert(gw_guest_epoll_ready(fd, sample) == !!events);
  assert(gw_guest_epoll_ready(fd, sample) == !!events);
  int found = gw_guest_epoll_events(fd, &event, 1, sample);
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
  assert(found == (events != 0));
  if (events) {
    assert(event.events == events && event.data.u64 == data);
  }
}

static int reap(void) {
  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  int removed = gw_guest_epoll_reap();
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
  return removed;
}

static int stop(void) {
  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  int error = gw_guest_epoll_stop();
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
  return error;
}

static void check_probe_batches(void) {
  enum { count = 65 };

  int fds[count];
  int ep = epoll_create1(EPOLL_CLOEXEC);
  assert(ep >= 0);
  active = 1;
  for (int i = 0; i < count; ++i) {
    struct epoll_event watch = {.events = EPOLLIN | EPOLLET,
                                .data.u64 = (unsigned)i};
    signal_fd = fds[i] = eventfd(0, EFD_CLOEXEC);
    assert(signal_fd >= 0);
    assert(!gw_guest_epoll_ctl(&targets, ep, EPOLL_CTL_ADD, signal_fd, &watch));
  }

  struct gw_signal_poll_sample sample = {0};
  check_events(ep, &sample, 0, 0);
  const int order[] = {64, 31, 32, 0};
  for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i) {
    int index = order[i];
    assert(!eventfd_write(fds[index], 1));
    struct rlimit saved;
    assert(!getrlimit(RLIMIT_NOFILE, &saved));
    struct rlimit reduced = saved;
    if (i == 2) {
      reduced.rlim_cur = 8;
      assert(!setrlimit(RLIMIT_NOFILE, &reduced));
    }
    check_events(ep, &sample, EPOLLIN, index);
    assert(!setrlimit(RLIMIT_NOFILE, &saved));
    check_events(ep, &sample, 0, 0);
  }

  /* Native and logical edges arriving together produce a single delivery
   * per watch. After the batch the native edge must also be drained. */
  assert(!eventfd_write(fds[10], 1));
  sample.pending = mask;
  sample.generation = 1;
  for (int i = 0; i < count; ++i) {
    check_events(ep, &sample, EPOLLIN, (i + 1) % count);
  }
  check_events(ep, &sample, 0, 0);
  assert(!close(ep) && reap());
  for (int i = 0; i < count; ++i) {
    assert(!close(fds[i]));
  }
}

int main(void) {
  int parent = epoll_create1(EPOLL_CLOEXEC);
  int child = epoll_create1(EPOLL_CLOEXEC);
  signal_fd = eventfd(0, EFD_CLOEXEC);
  assert(parent >= 0 && child >= 0 && signal_fd >= 0);
  active = 1;

  struct epoll_event watch = {.events = EPOLLIN | EPOLLONESHOT | EPOLLET,
                              .data.u64 = UINT64_C(0xfedcba9876543210)};
  reject_watch_map = 1;
  assert(gw_guest_epoll_ctl(&targets, child, EPOLL_CTL_ADD, signal_fd,
                            &watch) == -ENOMEM);
  assert(state.epolls && !state.epolls->count && !state.epoll_revision);
  reject_watch_map = 0;

  assert(
      !gw_guest_epoll_ctl(&targets, child, EPOLL_CTL_ADD, signal_fd, &watch));
  assert(gw_guest_epoll_ctl(&targets, child, EPOLL_CTL_ADD, signal_fd, NULL) ==
         -EFAULT);
  assert(gw_guest_epoll_ctl(&targets, child, EPOLL_CTL_ADD, signal_fd,
                            &watch) == -EEXIST);
  assert(state.epolls->count == 1 && state.epoll_revision == 1);
  struct epoll_event nested = {.events = EPOLLIN | EPOLLET, .data.u64 = 29};
  assert(!gw_guest_epoll_ctl(&targets, parent, EPOLL_CTL_ADD, child, &nested));
  assert(atomic_load(&state.epoll_count) == 2 && stop() == EBUSY);

  struct gw_signal_poll_sample sample = {.pending = mask, .generation = 1};
  check_events(parent, &sample, EPOLLIN, nested.data.u64);
  check_events(parent, &sample, 0, 0);
  check_events(child, &sample, EPOLLIN, watch.data.u64);
  sample.generation = 2;
  check_events(child, &sample, 0, 0);
  check_events(parent, &sample, 0, 0);

  watch.data.u64 = 97;
  assert(
      !gw_guest_epoll_ctl(&targets, child, EPOLL_CTL_MOD, signal_fd, &watch));
  check_events(parent, &sample, EPOLLIN, nested.data.u64);
  check_events(child, &sample, EPOLLIN, 97);

  int alias = dup(child);
  assert(alias >= 0 && !close(child) && !reap());
  assert(gw_guest_epoll_known(alias) && atomic_load(&state.epoll_count) == 2);
  assert(!close(alias) && reap());
  assert(atomic_load(&state.epoll_count) == 1 && state.epolls &&
         !state.epolls->count && !state.epolls->cursor);
  int original = signal_fd;
  check_probe_batches();
  assert(!stop() && !state.epolls && state.monitor == -1);
  assert(!close(parent) && !close(original));
  puts("{\"result\":\"PASS\",\"nested_epoll_alias_reap\":true}");
}
