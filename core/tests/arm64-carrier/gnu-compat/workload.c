#define _GNU_SOURCE
#include "../retirement/module.h"
#include <ctype.h>
#include <errno.h>
#include <langinfo.h>
#include <locale.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

#define CHECK(condition)                                               \
  do {                                                                 \
    if (!(condition)) {                                                \
      static const char msg[] = "GNU compat failed: " #condition "\n"; \
      syscall(SYS_write, STDERR_FILENO, msg, sizeof msg - 1);          \
      _exit(74);                                                       \
    }                                                                  \
  } while (0)

static _Thread_local int child_marker;

struct handoff {
  pthread_mutex_t mutex;
  pthread_cond_t ready;
  pthread_rwlock_t lock;
  pthread_t parent;
  uintptr_t parent_tp;
  struct timespec deadline;
  int started;
};

static struct timespec future(clockid_t clock, long milliseconds) {
  struct timespec result;
  CHECK(!clock_gettime(clock, &result));
  result.tv_sec += milliseconds / 1000;
  result.tv_nsec += milliseconds % 1000 * 1000000;
  if (result.tv_nsec >= 1000000000) {
    ++result.tv_sec;
    result.tv_nsec -= 1000000000;
  }
  return result;
}

static void *native_child(void *argument) {
  struct handoff *task = argument;
  CHECK(pthread_self() != task->parent && !child_marker &&
        (uintptr_t)__builtin_thread_pointer() != task->parent_tp);
  sigset_t mask;
  CHECK(!pthread_sigmask(SIG_SETMASK, NULL, &mask));
  CHECK(sigismember(&mask, SIGUSR1) == 1 && sigismember(&mask, SIGQUIT) == 1);
  CHECK(uselocale(NULL) == LC_GLOBAL_LOCALE);

  errno = 407;
  child_marker = 28;
  CHECK(!pthread_mutex_timedlock(&task->mutex, &task->deadline));
  task->started = 1;
  CHECK(!pthread_cond_signal(&task->ready));
  CHECK(!pthread_mutex_unlock(&task->mutex));

  CHECK(!pthread_rwlock_timedrdlock(&task->lock, &task->deadline));
  CHECK(pthread_rwlock_trywrlock(&task->lock) == EBUSY);
  CHECK(!pthread_rwlock_unlock(&task->lock));
  CHECK(child_marker == 28 && errno == 407);
  return argument;
}

static void verify_mutex_kind(int kind) {
  pthread_mutexattr_t attr;
  pthread_mutex_t lock;
  CHECK(!pthread_mutexattr_init(&attr));
  CHECK(!pthread_mutexattr_settype(&attr, kind));
  CHECK(!pthread_mutex_init(&lock, &attr));
  CHECK(!pthread_mutexattr_destroy(&attr));
  CHECK(!pthread_mutex_lock(&lock));
  CHECK(lock.__data.__owner == syscall(SYS_gettid));

  if (kind == PTHREAD_MUTEX_RECURSIVE) {
    CHECK(!pthread_mutex_trylock(&lock));
    CHECK(lock.__data.__count == 2);
    CHECK(!pthread_mutex_unlock(&lock) && lock.__data.__count == 1);
  } else {
    struct timespec deadline = future(CLOCK_REALTIME, 1000);
    CHECK(pthread_mutex_timedlock(&lock, &deadline) == EDEADLK);
  }
  CHECK(!pthread_mutex_unlock(&lock));
  CHECK(!pthread_mutex_destroy(&lock));
}

static void verify_thread_and_locks(void) {
  struct handoff task = {
      .mutex = PTHREAD_MUTEX_INITIALIZER,
      .ready = PTHREAD_COND_INITIALIZER,
      .lock = PTHREAD_RWLOCK_INITIALIZER,
      .parent = pthread_self(),
      .parent_tp = (uintptr_t)__builtin_thread_pointer(),
      .deadline = future(CLOCK_REALTIME, 2000),
  };

  /* Test the timeout path before the child can signal. */
  CHECK(!pthread_mutex_lock(&task.mutex));
  struct timespec past = {0};
  CHECK(pthread_cond_timedwait(&task.ready, &task.mutex, &past) == ETIMEDOUT);
  CHECK(task.mutex.__data.__owner == syscall(SYS_gettid));

  CHECK(!pthread_rwlock_trywrlock(&task.lock));
  CHECK(pthread_rwlock_tryrdlock(&task.lock) == EBUSY);

  pthread_attr_t attr;
  sigset_t explicit_mask;
  pthread_t rejected;
  CHECK(!sigemptyset(&explicit_mask));
  CHECK(!pthread_attr_init(&attr));
  CHECK(!pthread_attr_setsigmask_np(&attr, &explicit_mask));
  CHECK(pthread_create(&rejected, &attr, native_child, &task) == ENOTSUP);
  CHECK(!pthread_attr_destroy(&attr));

  pthread_t child;
  int create = pthread_create(&child, NULL, native_child, &task);
  if (create != 0) {
    dprintf(STDERR_FILENO, "GNU pthread_create failed: %d\n", create);
    _exit(75);
  }
  while (!task.started) {
    CHECK(!pthread_cond_timedwait(&task.ready, &task.mutex, &task.deadline));
  }
  CHECK(task.mutex.__data.__owner == syscall(SYS_gettid));
  CHECK(!pthread_mutex_unlock(&task.mutex));
  CHECK(!pthread_rwlock_unlock(&task.lock));

  void *returned = NULL;
  CHECK(!pthread_join(child, &returned) && returned == &task);
  CHECK(pthread_join(task.parent, NULL) == EDEADLK);
  CHECK(pthread_detach(task.parent) == ENOTSUP);
  CHECK(!pthread_rwlock_destroy(&task.lock));
  CHECK(!pthread_cond_destroy(&task.ready));
  CHECK(!pthread_mutex_destroy(&task.mutex));
}

static void verify_locale(locale_t utf8) {
  CHECK(uselocale(NULL) == LC_GLOBAL_LOCALE && MB_CUR_MAX == 1);
  const int32_t **case_slot = __ctype_tolower_loc();
  const int32_t *before = *case_slot;
  CHECK(uselocale(utf8) == LC_GLOBAL_LOCALE && uselocale(NULL) == utf8);
  CHECK(!strcmp(nl_langinfo(CODESET), "UTF-8") && MB_CUR_MAX > 1);
  CHECK(__ctype_tolower_loc() == case_slot && *case_slot != before &&
        (*case_slot)['Q'] == 'q');
  mbstate_t state = {0};
  wchar_t value;
  CHECK(mbrtowc(&value, "\xc3\xa9", 2, &state) == 2 && value == 0xe9);
  CHECK(uselocale(LC_GLOBAL_LOCALE) == utf8 && MB_CUR_MAX == 1);
  CHECK(*case_slot == before && uselocale(NULL) == LC_GLOBAL_LOCALE);
}

static void verify_allocator(void) {
  const size_t block_size = 2 * 1024 * 1024;
  unsigned char *memory = calloc(block_size, 1);
  CHECK(memory && !memory[0] && !memory[block_size - 1]);
  memory[0] = 21;
  memory[block_size - 1] = 92;
  memory = realloc(memory, block_size * 2);
  CHECK(memory && memory[0] == 21 && memory[block_size - 1] == 92);
  free(memory);

  void *aligned = NULL;
  CHECK(!posix_memalign(&aligned, 4096, 9000) && aligned &&
        (uintptr_t)aligned % 4096 == 0);
  memset(aligned, 0x33, 9000);
  free(aligned);
}

void gw_compat_run(struct sample *sample) {
  verify_mutex_kind(PTHREAD_MUTEX_RECURSIVE);
  verify_mutex_kind(PTHREAD_MUTEX_ERRORCHECK);
  verify_thread_and_locks();
  verify_locale(sample->test_locale);
  verify_allocator();
  ++sample->compat_calls;
}
