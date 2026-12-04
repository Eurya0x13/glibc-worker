#define _GNU_SOURCE
#include "session.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static pthread_key_t key;
static int has_key;
static _Thread_local volatile int tls_marker;
static _Thread_local struct worker_sample *receiver;
static _Thread_local uintptr_t alternate_base;
static _Thread_local uintptr_t native_tp;
static _Thread_local pthread_t native_thread;
static _Thread_local volatile sig_atomic_t invalid_handler;

enum { ALT_SIZE = 64 * 1024 };

extern const char worker_window_begin[], worker_window_end[];
void worker_signal_window(_Atomic int *, _Atomic int *, int, _Atomic int *);

static int await(_Atomic int *stage, int target) {
  const struct timespec pause = {.tv_nsec = 1000000};
  for (int i = 0; i < 12000; ++i) {
    int value = atomic_load(stage);
    if (value >= target) {
      return value == target;
    }
    nanosleep(&pause, NULL);
  }
  return 0;
}

static void record_exit(void *opaque) {
  struct worker_sample *sample = opaque;
  atomic_store(&sample->destructor, atomic_load(&sample->phase) == WORKER_DONE);
}

__attribute__((destructor)) static void delete_key(void) {
  if (has_key) {
    pthread_key_delete(key);
  }
}

static int wait_for_signal(int pid) {
  sigset_t watched, mask, pending;
  sigemptyset(&watched);
  sigaddset(&watched, SIGWINCH);
  if (pthread_sigmask(SIG_SETMASK, NULL, &mask) ||
      sigismember(&mask, SIGWINCH) != 1) {
    return 0;
  }

  struct sigaction old, ignore = {.sa_handler = SIG_IGN};
  sigemptyset(&ignore.sa_mask);
  if (sigaction(SIGWINCH, NULL, &old) != -1 || errno != EBUSY ||
      sigaction(SIGWINCH, &ignore, NULL) != -1 || errno != EBUSY) {
    return 0;
  }

  const struct timespec timeout = {.tv_sec = 2};
  siginfo_t info;
  /* glibc normalizes the kernel's SI_TKILL in sigtimedwait.
   * https://github.com/bminor/glibc/blob/glibc-2.44/sysdeps/unix/sysv/linux/sigtimedwait.c
   */
  return sigtimedwait(&watched, &info, &timeout) == SIGWINCH &&
         info.si_code == SI_USER && info.si_pid == pid &&
         !sigpending(&pending) && sigismember(&pending, SIGWINCH) == 0;
}

static void handle_winch(int number, siginfo_t *packet, void *frame) {
  int saved = errno;
  const ucontext_t *interrupted = frame;
  uintptr_t stack = (uintptr_t)&saved;
#if defined(__x86_64__)
  uintptr_t pc = interrupted->uc_mcontext.gregs[REG_RIP];
#else
  uintptr_t pc = interrupted->uc_mcontext.pc;
#endif
  int count = atomic_load(&receiver->directed_signal);
  sigset_t active;
  if (number != SIGWINCH || packet->si_signo != SIGWINCH ||
      packet->si_pid != receiver->pid || packet->si_code != SI_TKILL ||
      gettid() != receiver->tid || pthread_self() != native_thread ||
      native_tp != (uintptr_t)__builtin_thread_pointer() || tls_marker != 67 ||
      stack - alternate_base >= ALT_SIZE ||
      pthread_sigmask(SIG_SETMASK, NULL, &active) ||
      sigismember(&active, SIGWINCH) != 1 ||
      sigismember(&active, SIGURG) != 1 ||
      sigismember(&interrupted->uc_sigmask, SIGWINCH) != 0 ||
      sigismember(&interrupted->uc_sigmask, SIGURG) != 0 ||
      (count == 1 && (pc < (uintptr_t)worker_window_begin ||
                      pc >= (uintptr_t)worker_window_end))) {
    invalid_handler = 1;
  }
  atomic_fetch_add(&receiver->directed_signal, 1);
  errno = saved;
}

static int receive_async(struct worker_sample *sample) {
  _Alignas(16) unsigned char alternate[ALT_SIZE];
  stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate};
  sigset_t winch, other;
  sigemptyset(&winch);
  sigaddset(&winch, SIGWINCH);
  sigemptyset(&other);
  sigaddset(&other, SIGURG);
  if (pthread_sigmask(SIG_BLOCK, &winch, NULL) ||
      pthread_sigmask(SIG_UNBLOCK, &other, NULL) || sigaltstack(&stack, NULL)) {
    return 0;
  }

  receiver = sample;
  alternate_base = (uintptr_t)alternate;
  native_tp = (uintptr_t)__builtin_thread_pointer();
  native_thread = pthread_self();
  struct sigaction previous, action = {.sa_sigaction = handle_winch,
                                       .sa_flags = SA_SIGINFO | SA_ONSTACK,
                                       .sa_mask = other};
  int registered = !sigaction(SIGWINCH, &action, &previous);
  int success = 0;
  if (registered) {
    struct sigaction requested = action, active;
    requested.sa_flags |= SA_RESTART;
    int installed = !sigaction(SIGWINCH, &requested, NULL) &&
                    !sigaction(SIGWINCH, NULL, &active) &&
                    active.sa_sigaction == handle_winch &&
                    active.sa_flags == requested.sa_flags;
    if (installed) {
      atomic_store(&sample->phase, WORKER_WAITING);
    }
    if (installed && await(&sample->resume, 1) &&
        !atomic_load(&sample->directed_signal)) {
      errno = EDOM;
      /* The two blocked sends coalesce. The one pending handler runs before
       * unblocking returns, with the original logical mask in its frame. */
      if (!pthread_sigmask(SIG_UNBLOCK, &winch, NULL) && errno == EDOM &&
          atomic_load(&sample->directed_signal) == 1 && !invalid_handler) {
        worker_signal_window(&sample->phase, &sample->directed_signal,
                             WORKER_ASYNC_READY, &sample->resume);
        success = atomic_load(&sample->directed_signal) == 2 &&
                  !invalid_handler && errno == EDOM;
      }
    }

    if (pthread_sigmask(SIG_BLOCK, &winch, NULL) ||
        sigaction(SIGWINCH, &previous, NULL)) {
      success = 0;
    }
  }
  if (sigaltstack(&(stack_t){.ss_flags = SS_DISABLE}, NULL)) {
    success = 0;
  }
  receiver = NULL;
  return success;
}

static void *work(void *opaque) {
  struct worker_sample *sample = opaque;
  sample->pid = getpid();
  sample->tid = gettid();
  tls_marker = 67;
  sample->error = pthread_setspecific(key, sample);
  if (sample->error) {
    atomic_store(&sample->phase, WORKER_DONE);
    return NULL;
  }
  int delivered;
  if (sample->async_signal) {
    delivered = receive_async(sample);
  } else {
    atomic_store(&sample->phase, WORKER_WAITING);
    delivered = await(&sample->resume, 1) && wait_for_signal(sample->pid);
    if (delivered) {
      atomic_store(&sample->directed_signal, 1);
    }
  }

  if (!delivered) {
    sample->error = EPROTO;
  } else {
    errno = EDOM;
    sample->value = WORKER_INPUT;
    atomic_store(&sample->phase, WORKER_CALL);
    if (!await(&sample->phase, WORKER_REPLY) ||
        sample->reply != WORKER_RESULT || tls_marker != 67 || errno != EDOM) {
      sample->error = EPROTO;
    }
  }
  atomic_store(&sample->phase, WORKER_DONE);
  if (sample->exit_with_pthread) {
    pthread_exit(NULL);
  }
  return NULL;
}

int worker_start(struct worker_sample *sample, pthread_t *thread) {
  int error = pthread_key_create(&key, record_exit);
  if (error) {
    return error;
  }
  has_key = 1;
  return pthread_create(thread, NULL, work, sample);
}
