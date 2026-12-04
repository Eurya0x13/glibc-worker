#define _GNU_SOURCE
#include "host-wait-probe.h"
#include "host_wait.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/log.h>
#endif

enum wait_kind { POLL, PPOLL, NANO, ABSOLUTE, EPOLL, FUTEX };

static const long syscall_number[] = {
    [POLL] = SYS_ppoll,           [PPOLL] = SYS_ppoll,
    [NANO] = SYS_clock_nanosleep, [ABSOLUTE] = SYS_clock_nanosleep,
    [EPOLL] = SYS_epoll_pwait,    [FUTEX] = SYS_futex,
};

enum delivery { GUEST, HOST, BOTH, MASKED, READY };

enum { DEADLINE_MS = 340, SEND_DELAY_MS = 105, TOLERANCE_MS = 45 };

struct test_case {
  enum wait_kind wait;
  enum delivery signal;
};

struct sender {
  const struct host_wait_probe *probe;
  pthread_t carrier;
  int tid, writer, status;
  struct test_case test;
};

static volatile sig_atomic_t host_hits;
static volatile sig_atomic_t host_late;
static struct timespec start;

static int64_t elapsed_ms(struct timespec before, struct timespec after) {
  return (after.tv_sec - before.tv_sec) * INT64_C(1000) +
         (after.tv_nsec - before.tv_nsec) / 1000000;
}

static void host_signal(int number, siginfo_t *info, void *frame) {
  (void)info;
  if (number == SIGWINCH) {
    gw_host_wait_host_signal_enter(frame);
    struct timespec now;
    if (!clock_gettime(CLOCK_MONOTONIC, &now)) {
      host_late = elapsed_ms(start, now) >= DEADLINE_MS - 2;
    }
    ++host_hits;
    gw_host_wait_host_signal_return();
  }
}

int host_wait_probe_await_syscall(int tid, long wanted) {
  char path[80], text[192];
  snprintf(path, sizeof path, "/proc/self/task/%d/syscall", tid);
  for (int i = 0; i < 650; ++i) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      return errno;
    }
    ssize_t length = read(fd, text, sizeof text - 1);
    close(fd);
    if (length > 0) {
      text[length] = 0;
      long number;
      if (sscanf(text, "%ld", &number) == 1 && number == wanted) {
        return 0;
      }
    }
    usleep(1000);
  }
  return ETIMEDOUT;
}

static int await_guest(const struct host_wait_probe *probe) {
  for (int i = 0; i < 650; ++i) {
    if (atomic_load(probe->entered)) {
      return 0;
    }
    usleep(1000);
  }
  return ETIMEDOUT;
}

static void *send_signals(void *argument) {
  struct sender *job = argument;
  job->status =
      host_wait_probe_await_syscall(job->tid, syscall_number[job->test.wait]);
  if (job->status) {
    return NULL;
  }
  usleep(SEND_DELAY_MS * 1000);

  if (job->test.signal != HOST) {
    job->status = job->probe->notify(job->probe->opaque);
    if (!job->status) {
      job->status = await_guest(job->probe);
    }
  }
  if (job->status) {
    return NULL;
  }
  if (job->test.signal == HOST || job->test.signal == BOTH ||
      job->test.signal == MASKED) {
    job->status = pthread_kill(job->carrier, SIGWINCH);
  } else if (job->test.signal == READY && write(job->writer, "x", 1) != 1) {
    job->status = errno;
  }
  return NULL;
}

static int call_wait(struct test_case test, struct pollfd *descriptor,
                     const sigset_t *mask, struct timespec *left, int epoll) {
  const struct timespec timeout = {.tv_nsec = DEADLINE_MS * 1000000};
  if (test.wait == POLL) {
    return gw_host_poll(descriptor, 1, DEADLINE_MS);
  }
  if (test.wait == PPOLL) {
    return gw_host_ppoll(descriptor, 1, &timeout, mask);
  }
  if (test.wait == NANO) {
    return gw_host_nanosleep(&timeout, left);
  }
  if (test.wait == EPOLL) {
    struct epoll_event event;
    int result = gw_host_epoll_wait(epoll, &event, 1, DEADLINE_MS);
    if (result == 1 && event.data.fd == descriptor->fd &&
        event.events == EPOLLIN) {
      descriptor->revents = POLLIN;
    }
    return result;
  }

  struct timespec deadline = start;
  deadline.tv_nsec += timeout.tv_nsec;
  if (deadline.tv_nsec >= 1000000000) {
    deadline.tv_nsec -= 1000000000;
    ++deadline.tv_sec;
  }
  if (test.wait == FUTEX) {
    _Atomic uint32_t word = 0;
    return gw_host_wait_futex(&word, 0, &deadline);
  }
  return gw_host_clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline,
                                 left);
}

static int check_result(struct test_case test, int result, int error,
                        int64_t elapsed, const struct timespec *left,
                        short revents) {
  int interrupted = test.signal == HOST || test.signal == BOTH;
  int ready = test.signal == READY;
  int expected = interrupted ? (test.wait == ABSOLUTE ? EINTR : -1) : ready;
  int expected_errno = interrupted && test.wait != ABSOLUTE ? EINTR : EDOM;
  if (test.wait == FUTEX && !interrupted) {
    expected = -1;
    expected_errno = ETIMEDOUT;
  }
  if (result != expected || error != expected_errno ||
      (ready && revents != POLLIN) ||
      host_hits != (interrupted || test.signal == MASKED) ||
      (test.signal == MASKED && !host_late)) {
    return EPROTO;
  }
  if (interrupted || ready) {
    if (elapsed < SEND_DELAY_MS - 2 || elapsed >= DEADLINE_MS - TOLERANCE_MS) {
      return ETIMEDOUT;
    }
  } else if (elapsed < DEADLINE_MS - 2 ||
             elapsed > DEADLINE_MS + TOLERANCE_MS) {
    return ETIMEDOUT;
  }
  if (test.wait == NANO && interrupted) {
    if (left->tv_sec != 0 || left->tv_nsec <= 0 ||
        left->tv_nsec >
            (DEADLINE_MS - SEND_DELAY_MS + TOLERANCE_MS) * 1000000) {
      return EPROTO;
    }
  } else if (left->tv_sec != -1 || left->tv_nsec != -1) {
    return EPROTO;
  }
  return 0;
}

static int evaluate(const struct host_wait_probe *probe, struct test_case test,
                    struct host_wait_report *report) {
  int descriptors[2];
  if (pipe2(descriptors, O_CLOEXEC)) {
    return errno;
  }
  int epoll = -1;
  if (test.wait == EPOLL) {
    epoll = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = descriptors[0]};
    if (epoll < 0 || epoll_ctl(epoll, EPOLL_CTL_ADD, descriptors[0], &event)) {
      int error = errno;
      if (epoll >= 0) {
        close(epoll);
      }
      close(descriptors[1]);
      close(descriptors[0]);
      return error;
    }
  }
  struct pollfd descriptor = {.fd = descriptors[0], .events = POLLIN};
  struct sender job = {.probe = probe,
                       .carrier = pthread_self(),
                       .tid = (int)syscall(SYS_gettid),
                       .writer = descriptors[1],
                       .test = test};

  sigset_t previous, original, temporary, after;
  pthread_sigmask(SIG_SETMASK, NULL, &previous);
  original = temporary = previous;
  sigdelset(&original, SIGWINCH);
  sigdelset(&temporary, SIGWINCH);
  if (test.wait == PPOLL && test.signal == HOST) {
    sigaddset(&original, SIGWINCH);
  } else if (test.signal == MASKED) {
    sigaddset(&temporary, SIGWINCH);
  }
  pthread_sigmask(SIG_SETMASK, &original, NULL);

  host_hits = host_late = 0;
  atomic_store(probe->entered, 0);
  atomic_store(probe->hidden, 0);
  pthread_t sender;
  int status = pthread_create(&sender, NULL, send_signals, &job);
  if (!status) {
    struct timespec end, left = {-1, -1};
    clock_gettime(CLOCK_MONOTONIC, &start);
    errno = EDOM;
    int result = call_wait(test, &descriptor, &temporary, &left, epoll);
    int error = errno;
    clock_gettime(CLOCK_MONOTONIC, &end);
    if (pthread_join(sender, NULL)) {
      abort();
    }
    int64_t elapsed = elapsed_ms(start, end);
    status = job.status ? job.status
                        : check_result(test, result, error, elapsed, &left,
                                       descriptor.revents);
    pthread_sigmask(SIG_SETMASK, NULL, &after);
    int expect_guest = test.signal != HOST;
    if (!status &&
        (atomic_load(probe->hidden) != expect_guest ||
         atomic_load(probe->entered) != expect_guest ||
         sigismember(&after, SIGWINCH) != sigismember(&original, SIGWINCH))) {
      status = EPROTO;
    }
    if (status) {
      char message[192];
      snprintf(message, sizeof message,
               "host wait=%d signal=%d status=%d result=%d errno=%d "
               "elapsed_ms=%lld remaining=%ld:%ld guest=%d hidden=%d host=%d "
               "host_late=%d",
               test.wait, test.signal, status, result, error,
               (long long)elapsed, left.tv_sec, left.tv_nsec,
               atomic_load(probe->entered), atomic_load(probe->hidden),
               host_hits, host_late);
#ifdef __ANDROID__
      __android_log_write(ANDROID_LOG_ERROR, "GWEmbedded", message);
#else
      fprintf(stderr, "%s\n", message);
#endif
    } else {
      ++report->cases;
      report->hidden += expect_guest;
      report->visible += host_hits;
      report->readiness += test.signal == READY;
    }
  }
  pthread_sigmask(SIG_SETMASK, &previous, NULL);
  if (epoll >= 0) {
    close(epoll);
  }
  close(descriptors[1]);
  close(descriptors[0]);
  return status;
}

int host_wait_probe_run(const struct host_wait_probe *probe,
                        struct host_wait_report *report) {
  const struct test_case cases[] = {
      {POLL, GUEST},     {POLL, HOST},     {POLL, BOTH},     {POLL, READY},
      {PPOLL, GUEST},    {PPOLL, HOST},    {PPOLL, BOTH},    {PPOLL, MASKED},
      {PPOLL, READY},    {NANO, GUEST},    {NANO, HOST},     {NANO, BOTH},
      {ABSOLUTE, GUEST}, {ABSOLUTE, HOST}, {ABSOLUTE, BOTH}, {EPOLL, GUEST},
      {EPOLL, HOST},     {EPOLL, BOTH},    {EPOLL, READY},   {FUTEX, GUEST},
      {FUTEX, HOST},     {FUTEX, BOTH},
  };
  _Static_assert(sizeof cases / sizeof *cases == HOST_WAIT_PROBE_CASES,
                 "wait report matrix size");
  struct sigaction action = {.sa_sigaction = host_signal,
                             .sa_flags = SA_SIGINFO | SA_RESTART},
                   previous;
  if (sigemptyset(&action.sa_mask) || sigaction(SIGWINCH, &action, &previous)) {
    return errno;
  }

  int status = 0;
  for (size_t i = 0; i < sizeof cases / sizeof *cases && !status; ++i) {
    status = evaluate(probe, cases[i], report);
  }
  if (sigaction(SIGWINCH, &previous, NULL) && !status) {
    status = errno;
  }
  return status;
}
