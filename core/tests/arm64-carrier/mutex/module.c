#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

extern unsigned char *via_desc(void);
extern int tls_visit(void (*hold)(void));

#define REQUIRE(x)                                                  \
  do {                                                              \
    if (!(x)) {                                                     \
      static const char msg[] = "GNU mutex check failed: " #x "\n"; \
      syscall(SYS_write, STDERR_FILENO, msg, sizeof msg - 1);       \
      _exit(32);                                                    \
    }                                                               \
  } while (0)

static pthread_mutex_t contended = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t local[2], pshared, pi, errorcheck;
static int pi_available;
static int updates, owner_tid;

struct turn {
  _Atomic int holding;
  int holder_tid, waiter_tid;
};

static struct turn turns[2];

/* These run on the GNU loader's real bootstrap owner. */
__attribute__((constructor)) static void initialize(void) {
  pthread_mutexattr_t attr;
  REQUIRE(!pthread_mutexattr_init(&attr));
  REQUIRE(!pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_NORMAL));
  for (int i = 0; i < 2; i++) {
    REQUIRE(!pthread_mutex_init(&local[i], &attr));
  }

  REQUIRE(!pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED));
  REQUIRE(!pthread_mutex_init(&pshared, &attr));
  REQUIRE(!pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_PRIVATE));

  REQUIRE(!pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST));
  pthread_mutex_t robust;
  REQUIRE(pthread_mutex_init(&robust, &attr) == ENOTSUP);
  REQUIRE(!pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_STALLED));

  REQUIRE(!pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT));
  int rc = pthread_mutex_init(&pi, &attr);
  REQUIRE(rc == 0 || rc == ENOTSUP);
  pi_available = rc == 0;
  REQUIRE(!pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_NONE));

  REQUIRE(!pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK));
  REQUIRE(!pthread_mutex_init(&errorcheck, &attr));
  REQUIRE(!pthread_mutexattr_destroy(&attr));
  owner_tid = (int)syscall(SYS_gettid);
  REQUIRE(owner_tid > 0 && !pthread_mutex_lock(&errorcheck));
  REQUIRE(errorcheck.__data.__owner == owner_tid);
  REQUIRE(pthread_mutex_lock(&errorcheck) == EDEADLK);
}

static void check_boundaries(int i, int tid) {
  REQUIRE(!pthread_mutex_trylock(&local[i]));
  REQUIRE(local[i].__data.__owner == tid && local[i].__data.__nusers == 1);
  REQUIRE(pthread_mutex_trylock(&local[i]) == EBUSY);
  REQUIRE(!pthread_mutex_unlock(&local[i]));
  REQUIRE(!local[i].__data.__owner && !local[i].__data.__nusers);

  REQUIRE(pthread_mutex_trylock(&pshared) == ENOTSUP);
  REQUIRE(pthread_mutex_lock(&pshared) == ENOTSUP);
  if (pi_available) {
    REQUIRE(pthread_mutex_trylock(&pi) == ENOTSUP);
    REQUIRE(pthread_mutex_lock(&pi) == ENOTSUP);
  }
  /* The native owner keeps holding this lock throughout the test. */
#ifdef GW_EXPANDED_LOCKS
  REQUIRE(pthread_mutex_trylock(&errorcheck) == EBUSY);
  REQUIRE(pthread_mutex_unlock(&errorcheck) == EPERM);
#else
  REQUIRE(pthread_mutex_trylock(&errorcheck) == ENOTSUP);
  REQUIRE(pthread_mutex_lock(&errorcheck) == ENOTSUP);
  REQUIRE(pthread_mutex_unlock(&errorcheck) == ENOTSUP);
#endif
}

static void pause_briefly(void) {
  const struct timespec delay = {.tv_nsec = 1000000};
  syscall(SYS_nanosleep, &delay, NULL);
}

static void hold_for_waiter(struct turn *turn, int tid) {
  REQUIRE(!pthread_mutex_lock(&contended));
  REQUIRE(contended.__data.__owner == tid);
  turn->holder_tid = tid;
  ++updates;
  atomic_store(&turn->holding, 1);

  /* glibc's low-level lock becomes 2 on the actual contended futex path.
     Release only after the peer has entered that path. */
  for (int n = 0; n < 1000; n++) {
    if (__atomic_load_n(&contended.__data.__lock, __ATOMIC_RELAXED) == 2) {
      pause_briefly();
      REQUIRE(!pthread_mutex_unlock(&contended));
      return;
    }
    pause_briefly();
  }
  REQUIRE(0 && "contender never reached the slow path");
}

static void acquire_after_holder(struct turn *turn, int tid) {
  for (int n = 0; n < 1000 && !atomic_load(&turn->holding); n++) {
    pause_briefly();
  }
  REQUIRE(atomic_load(&turn->holding));
  REQUIRE(pthread_mutex_trylock(&contended) == EBUSY);

  REQUIRE(!pthread_mutex_lock(&contended));
  REQUIRE(contended.__data.__owner == tid);
  turn->waiter_tid = tid;
  ++updates;
  REQUIRE(!pthread_mutex_unlock(&contended));
}

/* Same entry contract as the integration fixture. Carrier i previously
   published 90 + i in its own TLS block while holding its read gate. */
int visit(void (*hold)(void)) {
  int i = (int)via_desc()[0] - 90;
  int tid = (int)syscall(SYS_gettid);
  REQUIRE((i == 0 || i == 1) && tid > 0 && tid != owner_tid);
  check_boundaries(i, tid);

  for (int k = 0; k < 2; k++) {
    if (i == k) {
      hold_for_waiter(&turns[k], tid);
    } else {
      acquire_after_holder(&turns[k], tid);
    }
  }
  return tls_visit(hold);
}

__attribute__((destructor)) static void verify_and_destroy(void) {
  int first = turns[0].holder_tid;
  int second = turns[1].holder_tid;
  REQUIRE(first > 0 && second > 0 && first != second);
  REQUIRE(turns[0].waiter_tid == second && turns[1].waiter_tid == first);
  REQUIRE(updates == 4 && !contended.__data.__owner &&
          !contended.__data.__nusers);
  REQUIRE(!pthread_mutex_destroy(&contended));

  REQUIRE(errorcheck.__data.__owner == owner_tid);
  REQUIRE(!pthread_mutex_unlock(&errorcheck));
  REQUIRE(!pthread_mutex_destroy(&errorcheck));
  REQUIRE(!pthread_mutex_destroy(&pshared));
  if (pi_available) {
    REQUIRE(!pthread_mutex_destroy(&pi));
  }
  for (int i = 0; i < 2; i++) {
    REQUIRE(!pthread_mutex_destroy(&local[i]));
  }
  printf(
      "mutex first_tid=%d second_tid=%d owner_tid=%d lock_word=%p "
      "slow_paths=2 updates=%d "
      "pi_initialized=%d\n",
      first, second, owner_tid, (void *)&contended.__data.__lock, updates,
      pi_available);
  fflush(stdout);
}
