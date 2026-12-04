#define _GNU_SOURCE
#include "host-carrier-signal.h"
#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

enum native_operation { LIBC_READ, RAW_READ, RAW_POLL };

static _Atomic unsigned host_process_hits;

static void host_process_signal(int number) {
  if (number == SIGWINCH) {
    atomic_fetch_add(&host_process_hits, 1);
  }
}

struct compat_sender {
  struct carrier_signal_sample *sample;
  int (*command)(enum request);
  enum native_operation operation;
  int writer, tid, status;
};

static void *send_while_blocked(void *opaque) {
  struct compat_sender *job = opaque;
  long number = job->operation == RAW_POLL ? SYS_ppoll : SYS_read;
  job->status = host_wait_probe_await_syscall(job->tid, number);
  if (!job->status) {
    job->status = job->command(CARRIER_SIGNAL_SEND);
  }
  if (job->operation != RAW_POLL) {
    for (int i = 0; i < 650 && !job->status; ++i) {
      if (atomic_load(&job->sample->phase) != CARRIER_ARMED) {
        break;
      }
      usleep(1000);
    }
    if (write(job->writer, "r", 1) != 1 && !job->status) {
      job->status = errno;
    }
  }
  return NULL;
}

static int native_wait(struct compat_sender *job, int reader) {
  if (job->operation == RAW_POLL) {
    struct pollfd descriptor = {.fd = reader, .events = POLLIN};
    struct timespec limit = {.tv_sec = 1};
    int result = syscall(SYS_ppoll, &descriptor, 1, &limit, NULL, 0);
    return result == -1 && errno == EINTR ? 0 : EPROTO;
  }

  ssize_t (*native_read)(int, void *, size_t) = dlsym(RTLD_DEFAULT, "read");
  if (!native_read && job->operation == LIBC_READ) {
    return ENOSYS;
  }
  char reply = 0;
  errno = EPIPE;
  ssize_t result = job->operation == RAW_READ
                       ? syscall(SYS_read, reader, &reply, 1)
                       : native_read(reader, &reply, 1);
  int error = errno;
  if (result != 1 || reply != 'r' || error != EPIPE) {
    __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM",
                        "Signal read result=%zd reply=%d errno=%d", result,
                        reply, error);
    return EPROTO;
  }
  return 0;
}

static int exercise(struct carrier_signal_sample *sample,
                    int (*command)(enum request), int number,
                    enum native_operation operation) {
  int descriptors[2];
  if (pipe2(descriptors, O_CLOEXEC)) {
    return errno;
  }
  struct compat_sender job = {.sample = sample,
                              .command = command,
                              .operation = operation,
                              .writer = descriptors[1],
                              .tid = gettid()};
  sample->number = number;
  sample->packet_value = number == CARRIER_QUEUED_SIGNAL ? 4177 : 0;
  atomic_store(&sample->phase, CARRIER_ARMED);

  pthread_t sender;
  __android_log_print(ANDROID_LOG_INFO, "GWSnappyVM",
                      "Carrier signal probe number=%d operation=%d tid=%d",
                      number, operation, job.tid);
  int error = pthread_create(&sender, NULL, send_while_blocked, &job);
  if (!error) {
    error = native_wait(&job, descriptors[0]);
    if (pthread_join(sender, NULL)) {
      abort();
    }
    if (job.status) {
      error = job.status;
    }
    if (!error && (atomic_load(&sample->phase) != CARRIER_DELIVERED ||
                   sample->tid != job.tid)) {
      error = EPROTO;
    }
  }
  close(descriptors[1]);
  close(descriptors[0]);
  return error;
}

int host_carrier_process_batch(struct carrier_signal_sample *sample,
                               int (*command)(enum request)) {
  struct sigaction action = {.sa_handler = host_process_signal}, previous;
  atomic_store(&host_process_hits, 0);
  atomic_store(&sample->process_delivered, 0);
  sigemptyset(&action.sa_mask);
  if (host_carrier_disposition(SIGWINCH, &action, &previous)) {
    return errno;
  }

  sample->process_batch = 1;
  int error = exercise(sample, command, SIGWINCH, RAW_READ);
  sample->process_batch = 0;
  if (!error && (atomic_load(&sample->process_delivered) != 4 ||
                 atomic_load(&host_process_hits))) {
    error = EPROTO;
  }
  if (!error && syscall(SYS_kill, getpid(), SIGWINCH)) {
    error = errno;
  }
  for (int i = 0; !error && i < 650 && !atomic_load(&host_process_hits); ++i) {
    usleep(1000);
  }
  if (!error && atomic_load(&host_process_hits) != 1) {
    error = EPROTO;
  }
  if (error) {
    __android_log_print(
        ANDROID_LOG_ERROR, "GWSnappyVM",
        "Process signal batch status=%d delivered=%d host=%u phase=%d", error,
        atomic_load(&sample->process_delivered),
        atomic_load(&host_process_hits), atomic_load(&sample->phase));
  }
  if (host_carrier_disposition(SIGWINCH, &previous, NULL) && !error) {
    error = errno;
  }
  return error;
}

int host_carrier_close_probe(struct carrier_signal_sample *sample,
                             int (*command)(enum request)) {
  atomic_store(&sample->delivered, 0);
  atomic_store(&sample->close_gate, 1);
  return exercise(sample, command, SIGUSR1, RAW_READ);
}

int host_carrier_compatibility_cases(struct carrier_signal_sample *sample,
                                     int (*command)(enum request)) {
  int error = exercise(sample, command, SIGUSR1, RAW_READ);
  if (!error) {
    error = exercise(sample, command, SIGUSR2, LIBC_READ);
  }
  if (!error) {
    error = exercise(sample, command, CARRIER_QUEUED_SIGNAL, RAW_POLL);
  }
  if (!error && (atomic_load(&sample->delivered) != 3 ||
                 atomic_load(&sample->native_jumps) != 2 ||
                 atomic_load(&sample->rejected_contexts) != 1)) {
    error = EPROTO;
  }
  return error ? error : host_carrier_process_batch(sample, command);
}
