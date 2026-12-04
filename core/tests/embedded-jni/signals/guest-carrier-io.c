#define _GNU_SOURCE
#include "carrier-signal-io.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/signalfd.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { QUEUED = CARRIER_QUEUED_SIGNAL, INTERRUPT = SIGALRM };
static struct carrier_io_case_state *active;

static void caught(int number);

static struct sigaction interruption_action(int restart) {
  struct sigaction action = {.sa_handler = caught};
  sigemptyset(&action.sa_mask);
  action.sa_flags = restart ? SA_RESTART : 0;
  return action;
}

static void caught(int number) {
  if (number != INTERRUPT) {
    return;
  }

  /* Replace the action while its snapshot is executing. The current read
   * must use the flags selected on entry rather than this new registration. */
  int saved = errno;
  struct sigaction next =
      interruption_action(active->test == CARRIER_IO_READ_INTERRUPT);
  atomic_store(&active->handler, sigaction(number, &next, NULL) ? -1 : 1);
  errno = saved;
}

static int send_record(pthread_t target, int value) {
  const union sigval payload = {.sival_int = value};
  return pthread_sigqueue(target, QUEUED, payload);
}

int guest_carrier_io_send(struct session *session, int release) {
  pthread_t target = (pthread_t)session->carrier.token;
  struct carrier_io_case_state *state = session->carrier_signal.io;
  if (!state) {
    return EINVAL;
  }
  if (release) {
    return send_record(target, 701);
  }
  return pthread_kill(target, INTERRUPT);
}

static int consume_queue(const sigset_t *set) {
  int error = pthread_kill(pthread_self(), INTERRUPT);
  if (error || (error = send_record(pthread_self(), 211))) {
    return error;
  }

  sigset_t physical = {0}, logical;
  if (syscall(SYS_rt_sigpending, &physical, sizeof(uint64_t)) ||
      sigpending(&logical)) {
    return errno;
  }
  if (sigismember(&physical, INTERRUPT) || sigismember(&physical, QUEUED) ||
      !sigismember(&logical, INTERRUPT) || !sigismember(&logical, QUEUED)) {
    return EPROTO;
  }

  int number;
  error = sigwait(set, &number);
  if (error || number != INTERRUPT) {
    return error ? error : EPROTO;
  }
  siginfo_t packet;
  if (sigwaitinfo(set, &packet) != QUEUED || packet.si_code != SI_QUEUE ||
      packet.si_value.sival_int != 211 || packet.si_pid != getpid()) {
    return EPROTO;
  }

  const struct timespec immediate = {0};
  return sigtimedwait(set, NULL, &immediate) == -1 && errno == EAGAIN ? 0
                                                                      : EPROTO;
}

static int ready(int fd, int epoll, int pending) {
  struct pollfd p = {.fd = fd, .events = POLLIN};
  struct timeval time = {0};
  struct epoll_event event;
  fd_set reads;
  FD_ZERO(&reads);
  FD_SET(fd, &reads);

  if (poll(&p, 1, 0) != pending || !!(p.revents & POLLIN) != pending ||
      select(fd + 1, &reads, NULL, NULL, &time) != pending ||
      !!FD_ISSET(fd, &reads) != pending ||
      epoll_wait(epoll, &event, 1, 0) != pending) {
    return EPROTO;
  }
  return !pending || ((event.events & EPOLLIN) && event.data.u64 == 0x991)
             ? 0
             : EPROTO;
}

static int descriptor_records(int fd, int epoll) {
  int error = ready(fd, epoll, 0);
  if (!error) {
    error = send_record(pthread_self(), 311);
  }
  if (!error) {
    const union sigval value = {.sival_int = 312};
    error = sigqueue(getpid(), QUEUED, value) ? errno : 0;
  }
  if (!error) {
    error = ready(fd, epoll, 1);
  }

  struct signalfd_siginfo records[2];
  struct iovec vectors[] = {{&records[0], sizeof records[0]},
                            {&records[1], sizeof records[1]}};
  if (!error &&
      (readv(fd, vectors, 2) != sizeof records ||
       records[0].ssi_signo != QUEUED || records[1].ssi_signo != QUEUED ||
       records[0].ssi_int != 311 || records[1].ssi_int != 312 ||
       (int32_t)records[0].ssi_code != SI_QUEUE ||
       (int32_t)records[1].ssi_code != SI_QUEUE)) {
    error = EPROTO;
  }
  if (!error && (ready(fd, epoll, 0) ||
                 read(fd, records, sizeof records) != -1 || errno != EAGAIN)) {
    error = EPROTO;
  }
  return error;
}

static int test_descriptors(const sigset_t *set) {
  int fd = signalfd(-1, set, SFD_NONBLOCK | SFD_CLOEXEC);
  if (fd < 0) {
    return errno;
  }
  int alias = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  int error = alias < 0 ? errno : 0;
  if (close(fd) && !error) {
    error = errno;
  }
  if (error) {
    if (alias >= 0) {
      close(alias);
    }
    return error;
  }

  struct epoll_event event = {.events = EPOLLIN | EPOLLET | EPOLLONESHOT,
                              .data.u64 = 0x991};
  int epoll = epoll_create1(EPOLL_CLOEXEC);
  if (epoll < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, alias, &event)) {
    error = errno;
  } else {
    error = descriptor_records(alias, epoll);
  }
  if (epoll >= 0) {
    close(epoll);
  }
  close(alias);
  return error;
}

static int blocking_io(struct carrier_io_case_state *state,
                       const sigset_t *set) {
  if (state->test == CARRIER_IO_TIMED_WAIT) {
    const struct timespec limit = {.tv_sec = 2};
    return sigtimedwait(set, NULL, &limit) == -1 && errno == EINTR ? 0 : EPROTO;
  }

  if (state->test == CARRIER_IO_SUSPEND) {
    sigset_t mask;
    int error = pthread_sigmask(SIG_SETMASK, NULL, &mask);
    if (error || !sigismember(&mask, INTERRUPT)) {
      return error ? error : EPROTO;
    }

    sigdelset(&mask, INTERRUPT);
    int valid = sigsuspend(&mask) == -1 && errno == EINTR;
    error = pthread_sigmask(SIG_SETMASK, NULL, &mask);
    return error ? error : valid && sigismember(&mask, INTERRUPT) ? 0 : EPROTO;
  }

  int fd = signalfd(-1, set, SFD_CLOEXEC);
  if (fd < 0) {
    return errno;
  }

  int valid;
  if (state->test == CARRIER_IO_POLL_INTERRUPT) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    valid = poll(&p, 1, 2000) == -1 && errno == EINTR;
  } else {
    struct signalfd_siginfo event;
    ssize_t count = read(fd, &event, sizeof event);
    if (state->test == CARRIER_IO_READ_RESTART) {
      valid = count == sizeof event && event.ssi_signo == QUEUED &&
              event.ssi_int == 701;
    } else {
      valid = count == -1 && errno == EINTR;
    }
  }
  int error = close(fd) ? errno : 0;
  return error ? error : valid ? 0 : EPROTO;
}

static int test_blocking(struct carrier_io_case_state *state,
                         const sigset_t *set) {
  struct sigaction action =
      interruption_action(state->test != CARRIER_IO_READ_INTERRUPT);
  struct sigaction previous;

  if (sigaction(INTERRUPT, &action, &previous)) {
    return errno;
  }
  active = state;
  int error = blocking_io(state, set);
  atomic_store(&state->returned, 1);
  active = NULL;
  if (sigaction(INTERRUPT, &previous, NULL) && !error) {
    error = errno;
  }
  return error;
}

int guest_carrier_io(struct carrier_io_case_state *state) {
  state->saved_errno = errno;
  sigset_t set, previous;
  sigemptyset(&set);
  sigaddset(&set, QUEUED);
  if (state->test == CARRIER_IO_QUEUE || state->test == CARRIER_IO_SUSPEND) {
    sigaddset(&set, INTERRUPT);
  }

  int error = pthread_sigmask(SIG_BLOCK, &set, &previous);
  if (error) {
    return error;
  }

  memcpy(&state->previous, &previous, sizeof state->previous);
  state->mask_saved = 1;
  state->detail = 1;
  if (state->test == CARRIER_IO_QUEUE) {
    error = consume_queue(&set);
    if (!error) {
      state->detail = 2;
      error = test_descriptors(&set);
    }
  } else {
    state->detail = 3;
    error = test_blocking(state, &set);
  }

  return error;
}

int guest_carrier_io_finish(struct carrier_io_case_state *state) {
  if (!state->mask_saved) {
    return 0;
  }

  /* The sender has joined, including any publication of a rescue packet.
   * Restore the previous mask only after removing test-owned packets. */
  sigset_t pending, previous = {0};
  memcpy(&previous, &state->previous, sizeof state->previous);
  sigemptyset(&pending);
  sigaddset(&pending, QUEUED);
  if (state->test == CARRIER_IO_QUEUE || state->test == CARRIER_IO_SUSPEND) {
    sigaddset(&pending, INTERRUPT);
  }
  const struct timespec immediate = {0};
  while (sigtimedwait(&pending, NULL, &immediate) > 0) {
  }
  int error = pthread_sigmask(SIG_SETMASK, &previous, NULL);
  errno = state->saved_errno;
  return error;
}
