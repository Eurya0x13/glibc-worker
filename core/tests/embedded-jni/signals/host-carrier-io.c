#define _GNU_SOURCE
#include "carrier-signal-io.h"
#include "host-wait-probe.h"
#include <android/log.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

struct sender {
  struct carrier_io_case_state *state;
  int (*command)(enum request);
  pid_t tid;
  int error;
};

static void *send_to_wait(void *argument) {
  struct sender *sender = argument;
  struct carrier_io_case_state *state = sender->state;
  long call = SYS_futex;
  if (state->test == CARRIER_IO_POLL_INTERRUPT) {
    call = SYS_ppoll;
  } else if (state->test == CARRIER_IO_SUSPEND) {
    call = SYS_rt_sigsuspend;
  }
  sender->error = host_wait_probe_await_syscall(sender->tid, call);
  if (!sender->error) {
    sender->error = sender->command(CARRIER_SIGNAL_SEND);
  }

  if (state->test == CARRIER_IO_READ_RESTART ||
      state->test == CARRIER_IO_READ_INTERRUPT) {
    /* Supply one record after the handler has run, including on failure.
     * A missing EINTR must become a bad read result, not strand the test. */
    for (unsigned i = 0; i < 500 && !atomic_load(&state->handler); ++i) {
      usleep(1000);
    }
    if (state->test == CARRIER_IO_READ_RESTART && !sender->error) {
      sender->error = host_wait_probe_await_syscall(sender->tid, SYS_futex);
    } else {
      for (unsigned i = 0; i < 500 && !atomic_load(&state->returned); ++i) {
        usleep(1000);
      }
    }
    if (!atomic_load(&state->returned)) {
      int error = sender->command(CARRIER_IO_RELEASE);
      if (!sender->error) {
        sender->error = error;
      }
    }
  }
  return NULL;
}

static int exercise(struct carrier_signal_sample *sample,
                    int (*command)(enum request), enum carrier_io_case test) {
  struct carrier_io_case_state state = {.test = test};
  struct sender sender = {.state = &state, .command = command, .tid = gettid()};
  sample->io = &state;

  pthread_t thread;
  int blocking = test != CARRIER_IO_QUEUE;
  int error =
      blocking ? pthread_create(&thread, NULL, send_to_wait, &sender) : 0;
  if (!error) {
    error = sample->run_io(&state);
    if (blocking && pthread_join(thread, NULL)) {
      abort();
    }
    int finished = sample->finish_io(&state);
    if (!error) {
      error = finished;
    }
    if (!error && blocking && atomic_load(&state.handler) != 1) {
      error = EPROTO;
    }
  }

  sample->io = NULL;
  if (error || sender.error) {
    __android_log_print(ANDROID_LOG_ERROR, "GWSnappyVM",
                        "Guest signal IO case=%d stage=%d result=%d sender=%d",
                        test, state.detail, error, sender.error);
  }
  return error ? error : sender.error;
}

int host_carrier_io(struct carrier_signal_sample *sample,
                    int (*command)(enum request)) {
  if (!sample->run_io) {
    return ENOTSUP;
  }

  sigset64_t before, after;
  int error = pthread_sigmask64(SIG_SETMASK, NULL, &before);
  if (error) {
    return error;
  }
  for (enum carrier_io_case test = CARRIER_IO_QUEUE;
       test <= CARRIER_IO_POLL_INTERRUPT; ++test) {
    error = exercise(sample, command, test);
    if (error) {
      return error;
    }
  }
  error = pthread_sigmask64(SIG_SETMASK, NULL, &after);
  if (error || memcmp(&before, &after, sizeof before)) {
    return error ? error : EPROTO;
  }

  __android_log_print(ANDROID_LOG_INFO, "GWEmbedded",
                      "CARRIER_SIGNAL_IO pid=%d tid=%d pending=1 sigwait=1 "
                      "sigwaitinfo=1 sigtimedwait=1 sigsuspend=1 fd_ready=3 "
                      "read_eintr=1 read_restart=1 poll_eintr=1 host_mask=1",
                      getpid(), gettid());
  return 0;
}
