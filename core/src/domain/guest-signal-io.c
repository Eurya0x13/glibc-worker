#define _GNU_SOURCE
#include "guest-signal-io.h"
#include "guest-descriptor-syscall.h"
#include "guest-epoll.h"
#include "guest-fd-lease.h"
#include "guest-fd-state.h"
#include "guest-ready.h"
#include "guest-signalfd.h"
#include "job-control.h"
#include "signal-consuming.h"
#include "signal-user-copy.h"
#include <dlfcn.h>
#include <errno.h>

static struct gw_signal_target *(*recipient)(void);

static int pending(sigset_t *set, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = current != NULL;
  return current ? gw_guest_sigpending(current, set) : 0;
}

static int consuming(const sigset_t *set, siginfo_t *information,
                     const struct timespec *timeout, gw_libc_wait_event event,
                     int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = current != NULL;
  if (current) {
    uint64_t mask;
    if (!gw_signal_user_copy_in(&mask, set, sizeof mask) &&
        (mask & GW_JOB_CONTROL_MASK) && !(mask & ~GW_JOB_CONTROL_MASK)) {
      *handled = 0;
      return 0;
    }
  }
  return current
             ? gw_guest_sigtimedwait(current, set, information, timeout, event)
             : 0;
}

static int open_signalfd(int descriptor, const sigset_t *set, int flags,
                         int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current ? gw_guest_signalfd(current, descriptor, set, flags, handled)
                 : 0;
}

static ssize_t read_signalfd(int descriptor, void *buf, size_t size,
                             enum gw_libc_io_policy policy,
                             struct gw_libc_fd_wait wait, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current ? gw_guest_signalfd_read(current, descriptor, buf, size,
                                          policy, wait, handled)
                 : 0;
}

static ssize_t readv_signalfd(int descriptor, const struct iovec *vectors,
                              int count, enum gw_libc_io_policy policy,
                              struct gw_libc_fd_wait wait, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current ? gw_guest_signalfd_readv(current, descriptor, vectors, count,
                                           policy, wait, handled)
                 : 0;
}

static int descriptor(enum gw_libc_descriptor_op op, int fd, int other,
                      int flags, enum gw_libc_io_policy policy, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current ? gw_guest_descriptor(current->registry, op, fd, other, flags,
                                       policy, handled)
                 : 0;
}

static long raw_descriptor(long number, const long args[6],
                           const struct gw_libc_raw_descriptor_io *io,
                           int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current
             ? gw_guest_descriptor_syscall(current, number, args, io, handled)
             : 0;
}

static int poll_descriptors(struct pollfd *fds, nfds_t count,
                            const struct timespec *time, const sigset_t *mask,
                            gw_libc_poll_wait wait, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current && gw_guest_readiness_active()
             ? gw_guest_poll(current, fds, count, time, mask, wait,
                             GW_IO_CANCELLABLE, NULL, handled)
             : 0;
}

static int select_descriptors(int n, fd_set *r, fd_set *w, fd_set *x,
                              struct timespec *time, const sigset_t *mask,
                              gw_libc_poll_wait wait, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = 0;
  return current && gw_guest_readiness_active()
             ? gw_guest_select(current, n, r, w, x, time, mask, wait,
                               GW_IO_CANCELLABLE, handled)
             : 0;
}

static int control_epoll(int epfd, int op, int fd,
                         const struct epoll_event *event, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = current != NULL;
  if (!current) {
    return 0;
  }
  int saved = errno;
  int result = gw_guest_epoll_ctl(current->registry, epfd, op, fd, event);
  errno = result < 0 ? -result : saved;
  return result < 0 ? -1 : result;
}

static int wait_epoll(int epfd, struct epoll_event *events, int count,
                      const struct timespec *time, const sigset_t *mask,
                      gw_libc_poll_wait wait, int *handled) {
  struct gw_signal_target *current = recipient();
  *handled = current != NULL;
  return current ? gw_guest_epoll_wait(current, epfd, events, count, time, mask,
                                       wait, GW_IO_CANCELLABLE)
                 : 0;
}

int gw_guest_signal_io_install(struct gw_signal_target *(*current)(void)) {
  if (!current || recipient) {
    return EINVAL;
  }

  int (*consume)(unsigned, const struct gw_libc_signal_consume_hook *) =
      dlsym(RTLD_DEFAULT, "__gw_domain_signal_consume_hook");
  int (*descriptors)(unsigned, const struct gw_libc_signalfd_hook *) =
      dlsym(RTLD_DEFAULT, "__gw_domain_signalfd_hook");
  if (!consume || !descriptors) {
    return ELIBBAD;
  }

  const struct gw_libc_signal_consume_hook wait = {
      .size = sizeof wait, .pending = pending, .wait = consuming};
  const struct gw_libc_signalfd_hook fd = {.size = sizeof fd,
                                           .open = open_signalfd,
                                           .read = read_signalfd,
                                           .readv = readv_signalfd,
                                           .descriptor = descriptor,
                                           .poll = poll_descriptors,
                                           .select = select_descriptors,
                                           .epoll_ctl = control_epoll,
                                           .epoll_wait = wait_epoll,
                                           .unwind = gw_guest_fd_lease_unwind,
                                           .restore = gw_guest_fd_lease_context,
                                           .raw = raw_descriptor};
  recipient = current;
  int error = consume(1, &wait);
  return error ? error : descriptors(GW_LIBC_SIGNALFD_VERSION, &fd);
}
