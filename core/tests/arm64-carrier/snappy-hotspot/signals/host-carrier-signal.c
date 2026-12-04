#define _GNU_SOURCE
#include <android/log.h>
#include "host-carrier-signal.h"
#include "host-private-wait.h"
#include "carrier-signal-io.h"
#include "../recovery/managed-recovery.h"
#include "host_wait.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const char host_signal_begin[], host_signal_end[];
void host_signal_window(_Atomic int *, int);

struct sender {
  struct carrier_signal_sample *sample;
  int (*command)(enum request);
  int status;
};

static void *send_to_carrier(void *opaque) {
  struct sender *sender = opaque;
  _Atomic int *phase = &sender->sample->phase;
  for (int i = 0; i < 3000; ++i) {
    if (atomic_load(phase)) {
      break;
    }
    usleep(1000);
  }

  int idle = 0;
  if (atomic_compare_exchange_strong(phase, &idle, CARRIER_FAILED) ||
      idle != CARRIER_ARMED) {
    return NULL;
  }

  sender->status = sender->command(CARRIER_SIGNAL_SEND);
  if (!sender->status) {
    for (int i = 0; i < 3000; ++i) {
      if (atomic_load(phase) != CARRIER_ARMED) {
        return NULL;
      }
      usleep(1000);
    }
  }
  int armed = CARRIER_ARMED;
  atomic_compare_exchange_strong(phase, &armed, CARRIER_FAILED);
  return NULL;
}

static int run_window(struct carrier_signal_sample *sample,
                      int (*command)(enum request),
                      const struct java_signal_window *window,
                      struct java_signal_evidence *evidence) {
  struct sender job = {.sample = sample, .command = command};
  stack_t before, after;
  sigset64_t mask, restored;
  if (sigaltstack(NULL, &before) ||
      pthread_sigmask64(SIG_SETMASK, NULL, &mask)) {
    return EPROTO;
  }

  pthread_t thread;
  int error = pthread_create(&thread, NULL, send_to_carrier, &job);
  if (error) {
    return error;
  }
  uintptr_t physical = (uintptr_t)__builtin_thread_pointer();
  uintptr_t x18_before, x18_after;
  errno = EPIPE;
  __asm__ volatile("mov %0, x18" : "=r"(x18_before));
  if (window) {
    error = java_signal_execute(window, &evidence->checksum);
  } else {
    host_signal_window(&sample->phase, CARRIER_ARMED);
  }
  __asm__ volatile("mov %0, x18" : "=r"(x18_after));
  int returned = errno == EPIPE && x18_before == x18_after &&
                 (uintptr_t)__builtin_thread_pointer() == physical;
  if (pthread_join(thread, NULL)) {
    abort();
  }
  if (job.status) {
    return job.status;
  }
  if (error) {
    return error;
  }

  if (!returned || atomic_load(&sample->phase) != CARRIER_DELIVERED ||
      sample->tid != gettid() ||
      (!window && (sample->pc < sample->begin || sample->pc >= sample->end)) ||
      sigaltstack(NULL, &after) ||
      pthread_sigmask64(SIG_SETMASK, NULL, &restored) ||
      memcmp(&mask, &restored, sizeof mask) || before.ss_sp != after.ss_sp ||
      before.ss_size != after.ss_size || before.ss_flags != after.ss_flags) {
    return EPROTO;
  }
  return 0;
}

static _Atomic unsigned host_winch;

static void record_winch(int number) {
  if (number == SIGWINCH) {
    atomic_fetch_add_explicit(&host_winch, 1, memory_order_relaxed);
  }
}

static int run_split_signal(struct carrier_signal_sample *sample,
                            int (*command)(enum request),
                            const struct java_signal_window *window,
                            struct java_signal_evidence *evidence) {
  struct sigaction before, ours = {.sa_handler = record_winch};
  sigemptyset(&ours.sa_mask);
  if (host_carrier_disposition(SIGWINCH, NULL, &before) ||
      before.sa_handler != SIG_DFL ||
      host_carrier_disposition(SIGWINCH, &ours, NULL)) {
    return EBUSY;
  }

  int error = EPROTO;
  if (!pthread_kill(pthread_self(), SIGWINCH) &&
      atomic_load(&host_winch) == 1 && !atomic_load(&sample->phase)) {
    error = run_window(sample, command, window, evidence);
  }
  if (!error && (atomic_load(&host_winch) != 1 ||
                 pthread_kill(pthread_self(), SIGWINCH) ||
                 atomic_load(&host_winch) != 2)) {
    error = EPROTO;
  }

  struct sigaction after;
  if (host_carrier_disposition(SIGWINCH, NULL, &after) ||
      after.sa_handler != record_winch ||
      host_carrier_disposition(SIGWINCH, &before, NULL)) {
    return error == EOWNERDEAD ? error : EBUSY;
  }
  return error;
}

static int send_wait_signal(void *argument) {
  struct sender *sender = argument;
  atomic_store(&sender->sample->phase, CARRIER_ARMED);
  return sender->command(CARRIER_SIGNAL_SEND);
}

static int run_waits(struct carrier_signal_sample *sample,
                     int (*command)(enum request),
                     struct host_wait_report *report) {
  struct sender sender = {.sample = sample, .command = command};
  const struct host_wait_probe probe = {
      .entered = &sample->wait_entered,
      .hidden = &sample->wait_hidden,
      .notify = send_wait_signal,
      .opaque = &sender,
  };
  int error = host_wait_probe_run(&probe, report);
  return error ? error : atomic_load(&sample->wait_failed) ? EPROTO : 0;
}

struct carrier_waits {
  JNIEnv *env;
  struct host_wait_report *report;
};

struct carrier_recovery {
  struct session *session;
  JNIEnv *env;
  int *expected_errno;
};

static int run_recovery(const struct carrier_recovery *recovery) {
  struct session *p = recovery->session;
  sigset64_t before_mask, after_mask;
  int error = pthread_sigmask64(SIG_SETMASK, NULL, &before_mask);
  if (error) {
    return error;
  }

  error = p->enter(p->token, p->ticket);
  if (error) {
    return error;
  }

  /* Verify the handler's write before any ordinary Guest code can set errno.
   * The final signal batch must preserve the value the DSO actually leaves. */
  int before = *p->guest_errno();
  error = before == *recovery->expected_errno
              ? managed_recovery_run(recovery->env, p)
              : EPROTO;
  int after = *p->guest_errno();
  if (!error) {
    *recovery->expected_errno = after;
  }
  int left = p->leave(p->token, p->ticket);
  if (!error && (pthread_sigmask64(SIG_SETMASK, NULL, &after_mask) ||
                 memcmp(&before_mask, &after_mask, sizeof before_mask))) {
    error = EPROTO;
  }
  __android_log_print(ANDROID_LOG_INFO, "GWSnappyVM",
                      "Managed recovery status=%d leave=%d guest_errno=%d/%d",
                      error, left, before, after);
  return error ? error : left;
}

/* A late-loaded JNI DSO can follow libc in the namespace lookup order.
 * Use the public Host action chain visible to the game. The cold bootstrap
 * archive's private sigaction entry is hidden in this DSO. */
int host_carrier_disposition(int number, const struct sigaction *action,
                             struct sigaction *previous) {
  int (*change)(int, const struct sigaction *, struct sigaction *) =
      dlsym(RTLD_DEFAULT, "sigaction");
  if (!change) {
    errno = ENOSYS;
    return -1;
  }
  return change(number, action, previous);
}

static void notification_mask(sigset64_t *mask) {
  sigemptyset64(mask);
  sigaddset64(mask, WORKER_NOTIFICATION);
}

int host_carrier_broker_open(struct carrier_signal_sample *sample,
                             int (*command)(enum request)) {
  sigset64_t private, original;
  notification_mask(&private);
  int error = pthread_sigmask64(SIG_BLOCK, &private, &original);
  if (error) {
    return error;
  }

  if (sigismember64(&original, WORKER_NOTIFICATION)) {
    return EBUSY;
  }

  error = command(CARRIER_SIGNAL_OPEN);
  if (!error && sample->bind) {
    error = sample->bind();
    if (error && command(CARRIER_SIGNAL_CLOSE)) {
      error = EOWNERDEAD;
    }
  }
  if (error == EOWNERDEAD) {
    return error;
  }

  int restored = pthread_sigmask64(SIG_SETMASK, &original, NULL);
  return restored ? EOWNERDEAD : error;
}

int host_carrier_broker_close(struct carrier_signal_sample *sample,
                              int (*command)(enum request)) {
  sigset64_t private, original;
  notification_mask(&private);
  if (pthread_sigmask64(SIG_BLOCK, &private, &original)) {
    return EOWNERDEAD;
  }

  /* All publishers are quiescent. Drain committed notifications before
   * returning the leased kernel number to its prior owner. */
  const struct timespec no_wait = {0};
  int pending;
  do {
    pending = sigtimedwait64(&private, NULL, &no_wait);
  } while (pending >= 0 || errno == EINTR);
  if (errno != EAGAIN || (sample->unbind && sample->unbind()) ||
      command(CARRIER_SIGNAL_CLOSE)) {
    return EOWNERDEAD;
  }

  struct sigaction restored;
  if (host_carrier_disposition(WORKER_NOTIFICATION, NULL, &restored) ||
      restored.sa_handler != SIG_DFL ||
      pthread_sigmask64(SIG_SETMASK, &original, NULL)) {
    return EOWNERDEAD;
  }
  return 0;
}

static int run_carrier(struct carrier_signal_sample *sample,
                       int (*command)(enum request),
                       const struct java_signal_window *window,
                       struct java_signal_evidence *evidence,
                       const struct carrier_waits *waits,
                       const struct carrier_recovery *recovery) {
  if (!window && !waits) {
    sample->begin = (uintptr_t)host_signal_begin;
    sample->end = (uintptr_t)host_signal_end;
  }

  int error = host_carrier_broker_open(sample, command);
  if (error) {
    return error;
  }

  if (sample->compatibility) {
    error = host_carrier_compatibility_cases(sample, command);
    if (!error) {
      error = host_carrier_io(sample, command);
    }
    if (!error && recovery) {
      error = run_recovery(recovery);
      if (!error) {
        error = host_carrier_process_batch(sample, command);
      }
    }
  } else if (waits) {
    error = run_waits(sample, command, waits->report);
    if (!error) {
      error = host_private_wait_run(sample, command, waits->env);
    }
  } else {
    error = run_split_signal(sample, command, window, evidence);
  }

  if (error == EOWNERDEAD) {
    return error;
  }
  int closed = host_carrier_broker_close(sample, command);
  return closed ? closed : error;
}

int host_carrier_signal(struct carrier_signal_sample *sample,
                        int (*command)(enum request), JNIEnv *env,
                        struct java_signal_evidence *evidence) {
  if (!evidence) {
    return run_carrier(sample, command, NULL, NULL, NULL, NULL);
  }

  struct java_signal_window window = {0};
  int error =
      java_signal_prepare(&window, env, &sample->phase, evidence->interpreted);
  if (!error) {
    sample->java = 1;
    error = run_carrier(sample, command, &window, evidence, NULL, NULL);
  }
  int verified = java_signal_finish(&window, sample->pc, evidence);
  return error ? error : verified;
}

int host_carrier_wait(struct carrier_signal_sample *sample,
                      int (*command)(enum request), JNIEnv *env,
                      struct host_wait_report *report) {
  int error = gw_host_wait_prepare();
  if (error) {
    return error;
  }
  sample->hide_host_wait = gw_host_wait_guest_signal;
  const struct carrier_waits waits = {.env = env, .report = report};
  return run_carrier(sample, command, NULL, NULL, &waits, NULL);
}

int host_carrier_compatibility(struct session *p, int (*command)(enum request),
                               JNIEnv *env, int *expected_errno) {
  p->carrier_signal.compatibility = 1;
  const struct carrier_recovery recovery = {
      .session = p, .env = env, .expected_errno = expected_errno};
  return run_carrier(&p->carrier_signal, command, NULL, NULL, NULL,
                     env ? &recovery : NULL);
}
