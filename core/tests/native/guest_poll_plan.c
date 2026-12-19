#define _GNU_SOURCE
#include "guest-epoll.h"
#include "guest-fd-state.h"
#include "guest-ready.h"
#include "guest-signalfd.h"
#include "signal-user-copy.h"
#include "nonlocal-mask.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

static struct gw_signal_targets registry;
static struct gw_signal_target *target;
static int signal_fd, replacement, peer, wakes;

static int notify(void *context, struct gw_signal_target *recipient) {
  (void)context;
  assert(recipient == target);
  return 0;
}

/* Replace the sole logical source while the writer is released. The next
 * pass must use the new identity and retain the original subscription. */
static int replace_on_wait(struct pollfd *fds, nfds_t count,
                           struct timespec *timeout, const void *mask) {
  (void)fds;
  (void)count;
  (void)timeout;
  (void)mask;
  assert(target->wait_link);
  if (++wakes == 1) {
    int handled;
    assert(gw_guest_descriptor(&registry, GW_DESCRIPTOR_DUP2, replacement,
                               signal_fd, 0, GW_IO_NOCANCEL,
                               &handled) == signal_fd);
    assert(handled);
  } else {
    assert(wakes == 2);
    assert(write(peer, "x", 1) == 1);
  }
  return 1;
}

/* Keep the original monitor alive under an alias while its numeric slot
 * points to an unrelated one-shot epoll, as in a private file table. */
static void check_peer_watches(const sigset_t *mask) {
  enum { count = 96 };

  int fds[count], handled;
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  for (int i = 0; i < count; ++i) {
    fds[i] = gw_guest_signalfd(target, -1, mask, SFD_NONBLOCK, &handled);
    assert(fds[i] >= 0 && handled);
  }
  assert(state->peer_watches > 0);
  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  assert(!gw_guest_signalfd_reap());
  const int order[] = {91, 0, 39, 40, 68, 8, 95, 17};
  for (size_t i = 0; i < sizeof order / sizeof order[0]; ++i) {
    int *fd = &fds[order[i]];
    assert(!syscall(SYS_close, *fd));
    *fd = -1;
  }
  assert(gw_guest_signalfd_reap() && state->count == count - 8);
  for (int i = 0; i < count; ++i) {
    if (fds[i] >= 0) {
      assert(gw_guest_signalfd_cookie(fds[i]));
    }
  }
  /* Exactly two event buffers, with survivors on both sides. */
  for (int i = 41; i < 74; ++i) {
    if (fds[i] >= 0) {
      assert(!syscall(SYS_close, fds[i]));
      fds[i] = -1;
    }
  }
  assert(gw_guest_signalfd_reap() && state->count == count - 40);
  assert(gw_guest_signalfd_cookie(fds[38]) &&
         gw_guest_signalfd_cookie(fds[74]));
  int slot = state->monitor;
  int saved = syscall(SYS_fcntl, slot, F_DUPFD_CLOEXEC, 0);
  int other = syscall(SYS_epoll_create1, EPOLL_CLOEXEC);
  int event = syscall(SYS_eventfd2, 1, EFD_CLOEXEC);
  assert(saved >= 0 && other >= 0 && event >= 0);
  struct epoll_event watch = {.events = EPOLLIN | EPOLLONESHOT, .data.u64 = 42};
  assert(!syscall(SYS_epoll_ctl, other, EPOLL_CTL_ADD, event, &watch));
  assert(syscall(SYS_dup3, other, slot, O_CLOEXEC) == slot);
  assert(!syscall(SYS_close, fds[1]));
  assert(gw_guest_signalfd_reap() && state->count == count - 41);
  assert(syscall(SYS_epoll_pwait, other, &watch, 1, 0, NULL, 8) == 1);
  assert(watch.data.u64 == 42);
  assert(syscall(SYS_dup3, saved, slot, O_CLOEXEC) == slot);
  assert(!syscall(SYS_close, fds[2]));
  assert(gw_guest_signalfd_reap() && state->count == count - 42);

  /* Adding a descriptor when the monitor is unavailable leaves a gap.
   * Restoring the original monitor must not hide a close in that gap. */
  assert(syscall(SYS_dup3, other, slot, O_CLOEXEC) == slot);
  gw_guest_fds_unlock();
  int extra = gw_guest_signalfd(target, -1, mask, SFD_NONBLOCK, &handled);
  assert(handled && extra >= 0);
  gw_guest_fds_lock();
  assert(state->peer_watches < 0);
  assert(syscall(SYS_dup3, saved, slot, O_CLOEXEC) == slot);
  assert(!syscall(SYS_close, saved) && !syscall(SYS_close, event));
  assert(!syscall(SYS_close, other));
  assert(!syscall(SYS_close, extra));
  assert(gw_guest_signalfd_reap() && state->count == count - 42);
  for (int i = 3; i < count; ++i) {
    if (fds[i] >= 0) {
      assert(!syscall(SYS_close, fds[i]));
    }
  }
  assert(gw_guest_signalfd_reap() && !state->count && !state->peer_watches);
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
}

/* Exercise multiple complete batches and a tail. Bypass close hooks to
 * simulate descriptors released by a library outside the Guest adapters. */
static void check_reap(const sigset_t *mask) {
  enum { count = 50 };

  int fds[count], handled;
  for (int i = 0; i < count; ++i) {
    fds[i] = gw_guest_signalfd(target, -1, mask, SFD_NONBLOCK, &handled);
    assert(fds[i] >= 0 && handled);
  }
  int alias = dup(fds[0]);
  assert(alias >= 0);
  for (int i = 0; i < count; i += 2) {
    assert(!syscall(SYS_close, fds[i]));
  }

  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  assert(gw_guest_signalfd_reap());
  assert(gw_guest_fds_state()->count == count / 2 + 1);
  assert(!gw_guest_signalfd_reap());
  assert(gw_guest_signalfd_cookie(alias));
  for (int i = 1; i < count; i += 2) {
    assert(gw_guest_signalfd_cookie(fds[i]));
    assert(!syscall(SYS_close, fds[i]));
  }

  /* Force EINVAL for vector ppoll without invalidating open numbers. */
  struct rlimit original;
  assert(!getrlimit(RLIMIT_NOFILE, &original));
  struct rlimit reduced = original;
  reduced.rlim_cur = 8;
  assert(!setrlimit(RLIMIT_NOFILE, &reduced));
  assert(gw_guest_signalfd_reap());
  assert(!setrlimit(RLIMIT_NOFILE, &original));
  assert(gw_guest_fds_state()->count == 1 && gw_guest_signalfd_cookie(alias));
  assert(!syscall(SYS_close, alias));
  assert(gw_guest_signalfd_reap());
  assert(!gw_guest_fds_state()->count && !gw_guest_signalfd_reap());
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
}

/* Raw closes in permuted order exercise growth, reused numbers and both
 * watch and poll retirement. Check the identity of every survivor after
 * each batch, including entries moved more than once. */
static void check_churn(int count) {
  enum { maximum = 137 };

  int fds[maximum];
  uint64_t cookies[maximum];
  int native[maximum];
  assert(count <= maximum);
  for (int i = 0; i < count; ++i) {
    fds[i] = -1;
  }
  uint64_t physical = gw_nonlocal_mask_block();
  for (int round = 0; round < 24; ++round) {
    for (int i = 0; i < count; ++i) {
      if (fds[i] >= 0) {
        continue;
      }
      sigset_t mask;
      sigemptyset(&mask);
      sigaddset(&mask, i % 2 ? SIGUSR1 : SIGUSR2);
      int handled;
      fds[i] = gw_guest_signalfd(target, -1, &mask, SFD_NONBLOCK, &handled);
      assert(handled && fds[i] >= 0);
      gw_guest_fds_lock();
      cookies[i] = gw_guest_signalfd_cookie(fds[i]);
      native[i] = gw_guest_signalfd_native(cookies[i]);
      assert(cookies[i] && native[i] >= 0);
      gw_guest_fds_unlock();
    }

    int batch = round == 23 ? count : 1 + (round * 7) % 35;
    for (int j = 0; j < batch; ++j) {
      int i = (round + j * 19) % count;
      assert(!syscall(SYS_close, fds[i]));
      fds[i] = -1;
    }
    gw_guest_fds_lock();
    assert(gw_guest_signalfd_reap() && !gw_guest_signalfd_reap());
    assert(gw_guest_fds_state()->count == (size_t)(count - batch));
    for (int i = 0; i < count; ++i) {
      uint64_t mask;
      if (fds[i] < 0) {
        assert(!gw_guest_signalfd_mask(cookies[i], &mask));
        continue;
      }
      assert(gw_guest_signalfd_cookie(fds[i]) == cookies[i]);
      assert(gw_guest_signalfd_native(cookies[i]) == native[i]);
      assert(gw_guest_signalfd_mask(cookies[i], &mask));
      assert(mask == (UINT64_C(1) << ((i % 2 ? SIGUSR1 : SIGUSR2) - 1)));
    }
    gw_guest_fds_unlock();
  }
  gw_nonlocal_mask_restore(physical);
}

static uint64_t current_mask(void) {
  uint64_t mask;
  assert(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &mask, sizeof mask));
  return mask;
}

static void check_immediate(int empty) {
  const uint64_t before = current_mask();
  struct timespec zero = {0};
  const int sizes[] = {1, 8, 16, 17, 64, 251, 252};
  int handled;
  size_t page = sysconf(_SC_PAGESIZE);
  struct pollfd *fds = mmap(NULL, page, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(fds != MAP_FAILED);
  for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; ++i) {
    int n = sizes[i];
    for (int j = 0; j < n; ++j) {
      fds[j] = (struct pollfd){j % 2 ? -1 : signal_fd, POLLIN, -1};
    }
    errno = EDOM;
    assert(gw_guest_poll(target, fds, n, &zero, NULL, NULL, GW_IO_NOCANCEL,
                         NULL, &handled) == (n + 1) / 2);
    assert(errno == EDOM && handled && !target->wait_link);
    assert(current_mask() == before);
    for (int j = 0; j < n; ++j) {
      assert(fds[j].fd == (j % 2 ? -1 : signal_fd));
      assert(fds[j].events == POLLIN && fds[j].revents == (j % 2 ? 0 : POLLIN));
    }
    assert(!mprotect(fds, page, PROT_READ));
    assert(gw_guest_poll(target, fds, n, &zero, NULL, NULL, GW_IO_NOCANCEL,
                         NULL, &handled) == -1);
    assert(errno == EFAULT && handled && !target->wait_link);
    assert(current_mask() == before);
    assert(!mprotect(fds, page, PROT_READ | PROT_WRITE));
  }
  assert(!munmap(fds, page));

  const int limits[] = {16, 17, 64, 65, 128};
  for (size_t i = 0; i < sizeof limits / sizeof limits[0]; ++i) {
    if (signal_fd >= limits[i] || empty >= limits[i]) {
      continue;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(signal_fd, &set);
    FD_SET(empty, &set);
    assert(gw_guest_select(target, limits[i], &set, NULL, NULL, &zero, NULL,
                           NULL, GW_IO_NOCANCEL, &handled) == 1);
    assert(handled && FD_ISSET(signal_fd, &set) && !FD_ISSET(empty, &set));
    assert(!target->wait_link && current_mask() == before);
  }
}

static void check_vector_import(const sigset_t *original) {
  const uint64_t before = current_mask();
  struct gw_libc_fd_wait wait = {0};
  int handled;
  size_t page = sysconf(_SC_PAGESIZE);
  char *region = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(region != MAP_FAILED);
  assert(!mprotect(region + page, page, PROT_NONE));

  enum { count = 65 };
  struct iovec *vectors = (struct iovec *)(region + page) - count;
  struct signalfd_siginfo record;
  vectors[0] = (struct iovec){&record, sizeof record};
  siginfo_t info = {.si_signo = SIGUSR1, .si_code = SI_QUEUE};
  assert(!gw_signal_targets_send(&registry, target->key, target->tid, &info)
              .status);
  assert(gw_guest_signalfd_readv(target, signal_fd, vectors, count + 1,
                                 GW_IO_NOCANCEL, wait, &handled) == -1);
  assert(handled && errno == EFAULT && current_mask() == before);
  assert(gw_guest_signalfd_readv(target, signal_fd, vectors, count,
                                 GW_IO_NOCANCEL, wait,
                                 &handled) == sizeof record);
  assert(handled && record.ssi_signo == SIGUSR1 && current_mask() == before);
  assert(gw_guest_signalfd_readv(target, signal_fd, vectors, count,
                                 GW_IO_NOCANCEL, wait, &handled) == -1);
  assert(handled && errno == EAGAIN);

  /* An alias can add a native job-control mask even with no spare fd.
   * Updating an existing description must not allocate another signalfd. */
  int alias = dup(signal_fd);
  assert(alias >= 0);
  sigset_t mask = *original;
  sigaddset(&mask, SIGCONT);
  struct rlimit saved;
  assert(!getrlimit(RLIMIT_NOFILE, &saved));
  struct rlimit exhausted = saved;
  exhausted.rlim_cur = 0;
  assert(!setrlimit(RLIMIT_NOFILE, &exhausted));
  int updated = gw_guest_signalfd(target, alias, &mask, 0, &handled);
  assert(!setrlimit(RLIMIT_NOFILE, &saved));
  assert(handled && updated == alias);
  sigdelset(&mask, SIGCONT);
  sigaddset(&mask, SIGUSR2);
  assert(gw_guest_signalfd(target, alias, &mask, 0, &handled) == alias);
  assert(handled && !close(alias));

  /* The first record overwrites the last iovec. Its destination must have
   * been imported before the first dequeue, also on per-vector kernels. */
  void *first = region + page - sizeof record;
  vectors[0] = (struct iovec){first, sizeof record};
  vectors[count - 1] = (struct iovec){&record, sizeof record};
  assert(!gw_signal_targets_send(&registry, target->key, target->tid, &info)
              .status);
  info.si_signo = SIGUSR2;
  assert(!gw_signal_targets_send(&registry, target->key, target->tid, &info)
              .status);
  assert(gw_guest_signalfd_readv(target, signal_fd, vectors, count,
                                 GW_IO_NOCANCEL, wait,
                                 &handled) == 2 * sizeof record);
  assert(handled && record.ssi_signo == SIGUSR2);
  assert(((struct signalfd_siginfo *)first)->ssi_signo == SIGUSR1);
  assert(gw_guest_signalfd(target, signal_fd, original, 0, &handled) ==
         signal_fd);
  assert(handled && current_mask() == before);
  assert(!munmap(region, page * 2));
}

int main(void) {
  gw_signal_targets_init(&registry, 0, 4096, notify, NULL);
  assert(!gw_signal_targets_enable_waits(&registry));
  assert(!gw_signal_target_open(&registry, 1, syscall(SYS_gettid), 0, NULL,
                                &target));
  gw_guest_fds_publish(&registry);
  assert(!gw_signal_user_copy_prepare());
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGUSR1);
  check_peer_watches(&mask);
  check_reap(&mask);
  check_churn(47);
  check_churn(137);
  int handled;
  signal_fd = gw_guest_signalfd(target, -1, &mask, SFD_NONBLOCK, &handled);
  assert(signal_fd >= 0 && handled);
  check_vector_import(&mask);
  int pipefd[2], pair[2];
  assert(!pipe(pipefd));
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  struct timespec zero = {0};
  struct pollfd fds[] = {{pipefd[0], POLLIN, -1},  {pair[0], POLLIN, -1},
                         {-1, POLLIN, -1},         {signal_fd, POLLIN, -1},
                         {signal_fd, POLLOUT, -1}, {signal_fd, POLLIN, -1}};
  assert(!gw_guest_poll(target, fds, 3, &zero, NULL, NULL, GW_IO_NOCANCEL, NULL,
                        &handled));
  assert(!handled && fds[0].revents == -1 && !target->wait_link);
  siginfo_t info = {.si_signo = SIGUSR1, .si_code = SI_QUEUE};
  assert(!gw_signal_targets_send(&registry, target->key, target->tid, &info)
              .status);
  errno = EDOM;
  assert(gw_guest_poll(target, fds, 6, &zero, NULL, NULL, GW_IO_NOCANCEL, NULL,
                       &handled) == 2);
  assert(errno == EDOM && handled && !target->wait_link);
  for (int i = 0; i < 6; ++i) {
    assert(fds[i].revents == (i == 3 || i == 5 ? POLLIN : 0));
  }
  check_immediate(pipefd[0]);
  int ep = epoll_create1(EPOLL_CLOEXEC);
  assert(ep >= 0);
  struct epoll_event event = {.events = EPOLLIN};
  assert(!gw_guest_epoll_ctl(&registry, ep, EPOLL_CTL_ADD, signal_fd, &event));
  struct pollfd nested[] = {{pipefd[0], POLLIN, -1}, {ep, POLLIN, -1}};
  assert(gw_guest_poll(target, nested, 2, &zero, NULL, NULL, GW_IO_NOCANCEL,
                       NULL, &handled) == 1);
  assert(handled && !nested[0].revents && nested[1].revents == POLLIN);
  assert(!gw_guest_epoll_ctl(&registry, ep, EPOLL_CTL_DEL, signal_fd, NULL));
  assert(!close(ep));

  fd_set read_set;
  FD_ZERO(&read_set);
  FD_SET(signal_fd, &read_set);
  FD_SET(pipefd[0], &read_set);
  int highest = signal_fd > pipefd[0] ? signal_fd : pipefd[0];
  assert(gw_guest_select(target, highest + 1, &read_set, NULL, NULL, &zero,
                         NULL, NULL, GW_IO_NOCANCEL, &handled) == 1);
  assert(handled && FD_ISSET(signal_fd, &read_set) &&
         !FD_ISSET(pipefd[0], &read_set));
  enum gw_signal_queue_source source;
  assert(gw_signal_target_deliver(target, &info, &source) == SIGUSR1);
  replacement = pair[0];
  peer = pair[1];
  assert(gw_guest_poll(target, &fds[3], 1, NULL, NULL, replace_on_wait,
                       GW_IO_NOCANCEL, NULL, &handled) == 1);
  assert(handled && wakes == 2 && fds[3].revents == POLLIN &&
         !target->wait_link);
  assert(!close(signal_fd));
  for (int i = 0; i < 2; ++i) {
    assert(!close(pair[i]) && !close(pipefd[i]));
  }
  assert(!gw_guest_signalfd_stop());
  assert(!gw_guest_epoll_stop());
  gw_signal_targets_close(&registry);
  assert(!gw_signal_target_release(target));
  assert(!gw_signal_targets_destroy(&registry));
  return 0;
}
