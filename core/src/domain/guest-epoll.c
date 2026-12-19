#define _GNU_SOURCE
#include "guest-epoll.h"
#include "guest-epoll-registry.h"
#include "guest-fd-state.h"
#include "guest-signalfd.h"
#include "nonlocal-mask.h"
#include "signal-user-copy.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/mman.h>
#include <sys/stat.h>

static int label(int fd, int command, off_t offset) {
  struct flock lock = {
      .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = offset, .l_len = 1};
  if (syscall(SYS_fcntl, fd, command, &lock) < 0) {
    return -errno;
  }
  return lock.l_type;
}

/* A Linux eventpoll open file description can own a byte-range OFD lock.
 * A probe on a different eventpoll file sees the lock; an alias of its owner
 * does not. The kernel drops it at final fput, even after SCM_RIGHTS or dup2.
 * https://github.com/torvalds/linux/blob/v6.12/fs/locks.c
 * https://github.com/torvalds/linux/blob/v5.4/fs/locks.c
 */
static int present(const struct epoll_file *file) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  return label(state->monitor, F_OFD_GETLK, file->label) == F_WRLCK;
}

static int claim_label(int fd, int64_t *claimed);

static int ensure_monitor(struct gw_guest_fd_state *state) {
  if (state->monitor < 0) {
    state->monitor = syscall(SYS_epoll_create1, EPOLL_CLOEXEC);
    if (state->monitor < 0) {
      return -errno;
    }
    struct stat identity;
    if (fstat(state->monitor, &identity)) {
      int error = errno;
      syscall(SYS_close, state->monitor);
      state->monitor = -1;
      return -error;
    }
    state->monitor_device = identity.st_dev;
    state->monitor_inode = identity.st_ino;
    /* An optional label for the peer watches. Failure leaves ordinary
     * epoll operations available and signalfd on its poll fallback. */
    state->monitor_label = 0;
    claim_label(state->monitor, &state->monitor_label);
  }

  return 0;
}

int gw_guest_peer_monitor(int witness, int create) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  if (create && ensure_monitor(state)) {
    return -1;
  }
  /* A native signalfd sharing the anon_inode sees our OFD lock, while
   * the owning monitor does not. A private table may reuse either fd. */
  struct stat observed;
  if (state->monitor < 0 || !state->monitor_label ||
      fstat(state->monitor, &observed) ||
      observed.st_dev != state->monitor_device ||
      observed.st_ino != state->monitor_inode ||
      label(witness, F_OFD_GETLK, state->monitor_label) != F_WRLCK ||
      label(state->monitor, F_OFD_GETLK, state->monitor_label) != F_UNLCK) {
    return -1;
  }
  return state->monitor;
}

int gw_guest_epoll_probe(int fd, int *may_be_socket) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  struct stat observed;
  if (fstat(fd, &observed)) {
    return -errno;
  }
  if (may_be_socket) {
    *may_be_socket = S_ISSOCK(observed.st_mode);
  }
  if (observed.st_mode & S_IFMT) {
    return -EINVAL;
  }

  int status = ensure_monitor(state);
  if (status) {
    return status;
  }

  /* A private epoll, watched by no application, distinguishes a real
   * eventpoll from other anon_inode files sharing its st_dev/st_ino. */
  if (syscall(SYS_epoll_ctl, fd, EPOLL_CTL_DEL, state->monitor, NULL) < 0 &&
      errno == ENOENT) {
    return 1;
  }
  return -errno;
}

int gw_guest_epoll_valid(int fd) {
  return gw_guest_epoll_probe(fd, NULL);
}

static struct epoll_file *find(int fd) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  struct stat observed;
  if (!state->epolls || fstat(fd, &observed) ||
      observed.st_dev != state->monitor_device ||
      observed.st_ino != state->monitor_inode) {
    return NULL;
  }
  for (struct epoll_file *file = state->epolls; file; file = file->next) {
    if (label(fd, F_OFD_GETLK, file->label) == F_UNLCK && present(file)) {
      return file;
    }
  }
  return NULL;
}

int gw_guest_epoll_known(int fd) {
  return find(fd) != NULL;
}

static const struct gw_epoll_registry_ops registry_ops;

static int allocate(size_t size, void **out) {
  void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) {
    return -errno;
  }

  *out = memory;
  return 0;
}

static void unmap(void *memory, size_t size) {
  munmap(memory, size);
}

static void close_probe(int fd) {
  syscall(SYS_close, fd);
}

static int claim_label(int fd, int64_t *claimed) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  int status;
  int64_t candidate;
  do {
    if (state->epoll_label == INT64_MAX - 1) {
      return -EOVERFLOW;
    }
    candidate = ++state->epoll_label;
    status = label(state->monitor, F_OFD_GETLK, candidate);
  } while (status == F_WRLCK || status == F_RDLCK);

  if (status < 0) {
    return status;
  }
  status = label(fd, F_OFD_SETLK, candidate);
  if (status < 0) {
    return status;
  }
  *claimed = candidate;
  return 0;
}

static int signal_exists(uint64_t cookie) {
  uint64_t mask;
  return gw_guest_signalfd_mask(cookie, &mask);
}

static int copy_event(struct epoll_event *out,
                      const struct epoll_event *event) {
  return gw_signal_user_copy_in_blocked(out, event, sizeof *out);
}

static int attach(int fd, struct epoll_file **output) {
  struct epoll_file *file = find(fd);
  if (file) {
    *output = file;
    return 0;
  }

  struct gw_guest_fd_state *state = gw_guest_fds_state();
  return gw_epoll_registry_attach(&state->epolls, &state->epoll_count, fd,
                                  output, &registry_ops);
}

int gw_guest_epoll_reap(void) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  return gw_epoll_registry_reap(&state->epolls, &state->epoll_count,
                                &registry_ops);
}

static int native_ctl(int epfd, int op, int fd, const struct epoll_event *ev) {
  return syscall(SYS_epoll_ctl, epfd, op, fd, ev) < 0 ? -errno : 0;
}

static int update_probe(int epfd, int op, struct epoll_source *watch) {
  /* Keep one native watch for the user-visible open file description and
   * one private watch for native readiness. The poll adapter merges logical
   * and native readiness into a single report, including edge and oneshot.
   * https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c
   */
  struct epoll_event quiet = {0};
  if (watch->cookie) {
    quiet.events = watch->event.events &
                   (EPOLLET | EPOLLONESHOT | EPOLLEXCLUSIVE | EPOLLWAKEUP);
  }
  int result = native_ctl(epfd, op, watch->number, &quiet);
  if (result || op == EPOLL_CTL_DEL) {
    return result;
  }

  int backing =
      watch->cookie ? gw_guest_signalfd_native(watch->cookie) : watch->number;
  int interested =
      watch->event.events & (watch->child ? EPOLLIN | EPOLLRDNORM : EPOLLIN);
  struct epoll_event event = {
      .events = interested ? EPOLLIN | (watch->event.events & EPOLLET) : 0};
  if (op == EPOLL_CTL_ADD) {
    watch->probe = syscall(SYS_epoll_create1, EPOLL_CLOEXEC);
  }
  if (watch->probe < 0) {
    result = -errno;
  } else {
    result = native_ctl(watch->probe, op, backing, &event);
  }
  if (result && op == EPOLL_CTL_ADD) {
    if (watch->probe >= 0) {
      syscall(SYS_close, watch->probe);
      watch->probe = -1;
    }
    native_ctl(epfd, EPOLL_CTL_DEL, watch->number, NULL);
  }
  return result;
}

static const struct gw_epoll_registry_ops registry_ops = {
    .allocate = allocate,
    .unmap = unmap,
    .close_probe = close_probe,
    .claim_label = claim_label,
    .present = present,
    .signal_exists = signal_exists,
    .copy_event = copy_event,
    .update_probe = update_probe};

static int control(int epfd, int op, int fd, const struct epoll_event *event) {
  uint64_t cookie = gw_guest_signalfd_cookie(fd);
  if (!cookie && gw_guest_epoll_valid(fd) != 1) {
    return native_ctl(epfd, op, fd, event);
  }

  int status = gw_guest_epoll_valid(epfd);
  if (status < 0) {
    return status;
  }
  if (epfd == fd) {
    return -EINVAL;
  }

  struct epoll_file *file, *child = NULL;
  status = attach(epfd, &file);
  if (!status && !cookie) {
    status = attach(fd, &child);
  }
  if (status) {
    return status;
  }
  if (file == child) {
    return -EINVAL;
  }

  struct epoll_source source = {
      .child = child, .cookie = cookie, .number = fd, .probe = -1};
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  return gw_epoll_watch_change(file, &state->epoll_revision, epfd, op, &source,
                               event, &registry_ops);
}

int gw_guest_epoll_ctl(struct gw_signal_targets *targets, int epfd, int op,
                       int fd, const struct epoll_event *event) {
  uint64_t physical = gw_nonlocal_mask_block();
  gw_guest_fds_lock();
  if (gw_guest_fds_state()->closed) {
    gw_guest_fds_unlock();
    gw_nonlocal_mask_restore(physical);
    return native_ctl(epfd, op, fd, event);
  }
  gw_guest_signalfd_reap();
  gw_guest_epoll_reap();
  int result = control(epfd, op, fd, event);
  if (!result) {
    gw_signal_targets_wake_waiters(targets);
  }
  gw_guest_fds_unlock();
  gw_nonlocal_mask_restore(physical);
  return result;
}

static int probe_ready(int fd) {
  struct pollfd probe = {.fd = fd, .events = POLLIN};
  struct timespec zero = {0};
  return syscall(SYS_ppoll, &probe, 1, &zero, NULL, 8) == 1 &&
         (probe.revents & POLLIN);
}

static uint64_t ready_revision(struct epoll_file *,
                               const struct gw_signal_poll_sample *);

static uint32_t readable_events(const struct epoll_source *watch) {
  return watch->event.events & (watch->child ? EPOLLIN | EPOLLRDNORM : EPOLLIN);
}

static int logical_ready(struct epoll_source *watch,
                         const struct gw_signal_poll_sample *sample,
                         uint64_t *child_revision) {
  uint64_t mask;
  int logical;
  if (watch->child) {
    *child_revision = ready_revision(watch->child, sample);
    logical = *child_revision != 0;
  } else {
    logical = gw_guest_signalfd_mask(watch->cookie, &mask) &&
              (sample->pending & mask);
  }

  /* Linux signalfd uses a shared waitqueue. Each actual enqueue or mask
   * update can requeue an edge even while an older matching signal remains.
   * A nested epoll can also become ready via ADD/MOD without a new signal.
   * https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c
   * https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c
   */
  return logical && (!(watch->event.events & EPOLLET) || !watch->seen ||
                     watch->generation != sample->generation ||
                     *child_revision > watch->observed);
}

/* Only cache negative native readiness within one pass under the writer.
 * A positive batch, or one rejected after RLIMIT_NOFILE shrank, switches
 * back to individual probes. Never report an event from a stale batch. */
struct probe_scan {
  size_t quiet_end;
  int individual;
};

static int scan_native(struct epoll_file *file, size_t index,
                       struct probe_scan *scan) {
  if (index < scan->quiet_end) {
    return 0;
  }
  if (!scan->individual && file->count - index > 1) {
    struct pollfd probes[32];
    size_t n = file->count - index;
    if (n > sizeof probes / sizeof probes[0]) {
      n = sizeof probes / sizeof probes[0];
    }
    for (size_t i = 0; i < n; ++i) {
      struct epoll_source *watch = &file->watches[index + i];
      probes[i] = (struct pollfd){
          .fd = !watch->disabled && readable_events(watch) ? watch->probe : -1,
          .events = POLLIN};
    }
    struct timespec zero = {0};
    long ready = syscall(SYS_ppoll, probes, n, &zero, NULL, 8);
    if (!ready) {
      scan->quiet_end = index + n;
      return 0;
    }
    scan->individual = 1;
    if (ready > 0) {
      return probes[0].revents & POLLIN;
    }
  }
  return probe_ready(file->watches[index].probe);
}

static int watch_ready(struct epoll_file *file, size_t index,
                       const struct gw_signal_poll_sample *sample,
                       uint64_t *child_revision, struct probe_scan *scan) {
  struct epoll_source *watch = &file->watches[index];
  /* Event delivery still drains the private probe after successful copy,
   * including when logical and native edges coincide. */
  return !watch->disabled && readable_events(watch) &&
         (logical_ready(watch, sample, child_revision) ||
          scan_native(file, index, scan));
}

static uint64_t ready_revision(struct epoll_file *file,
                               const struct gw_signal_poll_sample *sample) {
  uint64_t latest = 0;
  struct probe_scan scan = {0};
  for (size_t i = 0; i < file->count; ++i) {
    struct epoll_source *watch = &file->watches[i];
    uint64_t child = 0;
    if (watch_ready(file, i, sample, &child, &scan)) {
      uint64_t ready = watch->revision > child ? watch->revision : child;
      if (ready > latest) {
        latest = ready;
      }
    }
  }
  return latest;
}

int gw_guest_epoll_ready(int fd, const struct gw_signal_poll_sample *sample) {
  struct epoll_file *file = find(fd);
  if (!file) {
    return 0;
  }
  /* Poll needs just one readable watch. Nested edges still compute the
   * newest child revision, without moving any delivery cursor. */
  struct probe_scan scan = {0};
  for (size_t i = 0; i < file->count; ++i) {
    uint64_t child = 0;
    if (watch_ready(file, i, sample, &child, &scan)) {
      return 1;
    }
  }
  return 0;
}

static int native_events(int epfd, struct epoll_event *events, int maxevents) {
  int result = syscall(SYS_epoll_pwait, epfd, events, maxevents, 0, NULL, 8);
  return result < 0 ? -errno : result;
}

static int logical_events(struct epoll_file *file, struct epoll_event *user,
                          int maximum,
                          const struct gw_signal_poll_sample *sample) {
  if (!maximum) {
    return 0;
  }
  int written = 0;
  struct probe_scan scan = {0};
  size_t index = file->cursor;
  for (size_t visited = 0; visited < file->count; ++visited) {
    struct epoll_source *watch = &file->watches[index];
    uint64_t child_revision = 0;
    int ready = watch_ready(file, index, sample, &child_revision, &scan);
    if (++index == file->count) {
      index = 0;
      scan.quiet_end = 0;
    }
    if (!ready) {
      continue;
    }

    struct epoll_event event = watch->event;
    event.events = readable_events(watch);
    int error =
        gw_signal_user_copy_out_blocked(user + written, &event, sizeof event);
    if (error) {
      return written ? written : -error;
    }
    struct epoll_event ignored;
    native_events(watch->probe, &ignored, 1);
    watch->generation = sample->generation;
    watch->observed = child_revision;
    watch->seen = 1;
    watch->disabled = (watch->event.events & EPOLLONESHOT) != 0;
    file->cursor = index;
    scan.quiet_end = 0;
    if (++written == maximum) {
      break;
    }
  }
  return written;
}

int gw_guest_epoll_events(int fd, struct epoll_event *events, int maximum,
                          const struct gw_signal_poll_sample *sample) {
  struct epoll_file *file = find(fd);
  if (!file || !file->count) {
    return native_events(fd, events, maximum);
  }

  int first = 0, second = 0;
  if (file->normal_first) {
    first = native_events(fd, events, maximum);
    if (first >= 0 && first < maximum) {
      second = logical_events(file, events + first, maximum - first, sample);
    }
  } else {
    first = logical_events(file, events, maximum, sample);
    if (first >= 0 && first < maximum) {
      second = native_events(fd, events + first, maximum - first);
    }
  }
  file->normal_first = !file->normal_first;
  return first <= 0 ? (first ? first : second)
                    : first + (second > 0 ? second : 0);
}

static size_t collect_probes(struct epoll_file *file, struct pollfd *out,
                             size_t cap) {
  size_t count = 0;
  for (size_t i = 0; i < file->count; ++i) {
    struct epoll_source *watch = &file->watches[i];
    if (watch->disabled || !readable_events(watch)) {
      continue;
    }
    if (count < cap) {
      out[count] = (struct pollfd){.fd = watch->probe, .events = POLLIN};
    }
    ++count;
    if (!watch->child) {
      continue;
    }
    size_t added =
        collect_probes(watch->child, count < cap ? out + count : NULL,
                       count < cap ? cap - count : 0);
    if (added > SIZE_MAX - count) {
      return SIZE_MAX;
    }
    count += added;
  }
  return count;
}

size_t gw_guest_epoll_probes(int fd, struct pollfd *out, size_t capacity) {
  struct epoll_file *file = find(fd);
  return file ? collect_probes(file, out, capacity) : 0;
}

int gw_guest_epoll_stop(void) {
  struct gw_guest_fd_state *state = gw_guest_fds_state();
  int error = gw_epoll_registry_stop(&state->epolls, &state->epoll_count,
                                     &registry_ops);
  if (error) {
    return error;
  }

  if (state->monitor >= 0) {
    syscall(SYS_close, state->monitor);
    state->monitor = -1;
  }
  return 0;
}
