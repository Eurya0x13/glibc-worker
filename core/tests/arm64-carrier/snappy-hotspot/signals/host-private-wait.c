#define _GNU_SOURCE
#include "host-private-wait.h"
#include "host_wait.h"
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <unistd.h>

enum {
  PRIVATE_WAIT_MS = 260,
  PRIVATE_SEND_MS = 45,
  PRIVATE_GRACE_MS = 65,
};

struct interruption {
  struct carrier_signal_sample *sample;
  int (*command)(enum request);
  long number;
  int tid, error;
};

static void *interrupt_wait(void *argument) {
  struct interruption *job = argument;
  job->error = host_wait_probe_await_syscall(job->tid, job->number);
  if (!job->error) {
    usleep(PRIVATE_SEND_MS * 1000);
    job->error = host_wait_probe_await_syscall(job->tid, job->number);
  }
  if (!job->error) {
    atomic_store(&job->sample->phase, CARRIER_ARMED);
    job->error = job->command(CARRIER_SIGNAL_SEND);
  }
  return NULL;
}

static int begin_wait(struct interruption *job, pthread_t *sender) {
  atomic_store(&job->sample->wait_entered, 0);
  atomic_store(&job->sample->wait_hidden, 0);
  return pthread_create(sender, NULL, interrupt_wait, job);
}

static int end_wait(struct interruption *job, pthread_t sender, int adapted) {
  if (pthread_join(sender, NULL)) {
    abort();
  }
  if (job->error) {
    return job->error;
  }
  const struct carrier_signal_sample *sample = job->sample;
  return atomic_load(&sample->phase) == CARRIER_DELIVERED &&
                 atomic_load(&sample->wait_entered) == 1 &&
                 atomic_load(&sample->wait_hidden) == adapted &&
                 !atomic_load(&sample->wait_failed)
             ? 0
             : EPROTO;
}

static int deadline_kept(long elapsed_ms) {
  return elapsed_ms + 2 >= PRIVATE_WAIT_MS &&
         elapsed_ms <= PRIVATE_WAIT_MS + PRIVATE_GRACE_MS;
}

static int java_waits(struct interruption *job, JNIEnv *env) {
  jclass window = (*env)->FindClass(env, "probe/snappy/PrivateWait");
  jmethodID wait =
      window ? (*env)->GetStaticMethodID(env, window, "exercise", "(II)J")
             : NULL;
  if (!wait) {
    return EPROTO;
  }

  const char *const name[] = {"sleep", "monitor", "latch", "socket"};
  for (int i = 0; i < (int)(sizeof name / sizeof *name); ++i) {
    jlong baseline =
        (*env)->CallStaticLongMethod(env, window, wait, i, PRIVATE_WAIT_MS);
    if ((*env)->ExceptionCheck(env)) {
      return EPROTO;
    }

    job->number = i == 3 ? SYS_ppoll : SYS_futex;
    pthread_t sender;
    int error = begin_wait(job, &sender);
    if (error) {
      return error;
    }
    jlong actual =
        (*env)->CallStaticLongMethod(env, window, wait, i, PRIVATE_WAIT_MS);
    error = end_wait(job, sender, 0);
    long base_ms = baseline / 1000000, actual_ms = actual / 1000000;
    __android_log_print(ANDROID_LOG_INFO, "GWEmbedded",
                        "JVM_PRIVATE_WAIT pid=%d tid=%d name=%s syscall=%ld "
                        "baseline_ms=%ld elapsed_ms=%ld observed=%d",
                        getpid(), gettid(), name[i], job->number, base_ms,
                        actual_ms, !error);
    if ((*env)->ExceptionCheck(env) || error || !deadline_kept(base_ms) ||
        !deadline_kept(actual_ms)) {
      return error ? error : EPROTO;
    }
  }
  (*env)->DeleteLocalRef(env, window);
  return 0;
}

static long monotonic_ms(void) {
  struct timespec now;
  return clock_gettime(CLOCK_MONOTONIC, &now)
             ? -1
             : (long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int socket_wait(struct interruption *job, int socket, int adapted) {
  job->number = adapted ? SYS_ppoll : SYS_recvfrom;
  pthread_t sender;
  int error = begin_wait(job, &sender);
  if (error) {
    return error;
  }

  char byte;
  long start = monotonic_ms();
  int result;
  if (adapted) {
    /* A Host-owned receive site can wait on readiness using one deadline,
     * then call recv(MSG_DONTWAIT). It need not change the socket's shared
     * SO_RCVTIMEO or replay a receive that already transferred bytes. */
    struct pollfd descriptor = {.fd = socket, .events = POLLIN};
    result = gw_host_poll(&descriptor, 1, PRIVATE_WAIT_MS);
    if (result > 0) {
      result = (int)recv(socket, &byte, 1, MSG_DONTWAIT);
    }
  } else {
    result = (int)recv(socket, &byte, 1, 0);
  }

  int saved = errno;
  long end = monotonic_ms();
  error = end_wait(job, sender, adapted);
  long elapsed = end - start;
  int valid =
      start >= 0 && end >= 0 &&
      (adapted ? result == 0 && deadline_kept(elapsed)
               : result == -1 && saved == EINTR && elapsed >= PRIVATE_SEND_MS &&
                     elapsed < PRIVATE_WAIT_MS - 25);
  __android_log_print(ANDROID_LOG_INFO, "GWEmbedded",
                      "HOST_SOCKET_WAIT pid=%d tid=%d adapted=%d result=%d "
                      "errno=%d elapsed_ms=%ld observed=%d",
                      getpid(), gettid(), adapted, result, saved, elapsed,
                      !error);
  return error ? error : valid ? 0 : EPROTO;
}

int host_private_wait_run(struct carrier_signal_sample *sample,
                          int (*command)(enum request), JNIEnv *env) {
  struct interruption job = {
      .sample = sample, .command = command, .tid = gettid()};
  int error = java_waits(&job, env);
  if (error) {
    return error;
  }

  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) {
    return errno;
  }

  const struct timeval limit = {.tv_usec = PRIVATE_WAIT_MS * 1000};
  if (setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit)) {
    error = errno;
  } else {
    error = socket_wait(&job, pair[0], 0);
    if (!error) {
      error = socket_wait(&job, pair[0], 1);
    }
  }
  close(pair[0]);
  close(pair[1]);
  return error;
}
