#define _GNU_SOURCE
#include "shared.h"
#include "loader_image.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

extern long launch_guest(unsigned long, void *, void *);
static struct suite suite;
static pthread_key_t host_key;
static _Thread_local struct sample *current;
static _Thread_local volatile int host_tls = 72;
static _Thread_local volatile sig_atomic_t draining, signal_hits;
static _Atomic int host_dtors;

#define REQUIRE(x)                                                   \
  do {                                                               \
    if (!(x)) {                                                      \
      fprintf(stderr, "Host:%d %s errno=%d\n", __LINE__, #x, errno); \
      _Exit(2);                                                      \
    }                                                                \
  } while (0)

static void wait_for(_Atomic int *state, int wanted) {
  for (int i = 0; i < 30000; ++i) {
    if (atomic_load(state) >= wanted) {
      return;
    }
    usleep(1000);
  }
  REQUIRE(0);
}

static void host_key_dtor(void *ptr) {
  if (ptr != current || host_tls != 123) {
    _exit(5);
  }
  atomic_fetch_add(&host_dtors, 1);
}

/* The controlled Guest-capable registration participates in the same gate as
 * ordinary calls. A late signal may run Host code but cannot enter GNU. */
static void interrupt(int n) {
  struct sample *s = current;
  if (n != SIGWINCH || !s) {
    _exit(6);
  }
  int result = s->enter(s->token, s->ticket);
  if (draining) {
    if (result != EBUSY) {
      _exit(7);
    }
  } else {
    if (result || s->finish(s->token, s->ticket) != EBUSY ||
        s->leave(s->token, s->ticket)) {
      _exit(8);
    }
  }
  signal_hits++;
}

static void *run(void *arg) {
  struct sample *s = arg;
  int wave = (int)s->host_key_value;
  current = s;
  REQUIRE(host_tls == 72 && !pthread_setspecific(host_key, s));
  host_tls = 123;
  pthread_t host_self = pthread_self();
  s->physical = (uintptr_t)__builtin_thread_pointer();
  s->tid = syscall(SYS_gettid);
  atomic_fetch_add(&suite.ready[wave], 1);
  wait_for(&suite.bound, wave + 1);

  uint64_t mask_before = 0, mask_after = 0;
  stack_t alt_before, alt_after;
  REQUIRE(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &mask_before,
                   sizeof mask_before));
  REQUIRE(!sigaltstack(NULL, &alt_before));
  REQUIRE(!s->enter(s->token, s->ticket));
  REQUIRE(s->finish(s->token, s->ticket) == EBUSY);
  REQUIRE(!raise(SIGWINCH) && signal_hits == 1);
  if (s->check_high_keys) {
    REQUIRE(s->heap_state() == 0);
  }
  int rc = suite.run(s);
  if (rc) {
    fprintf(stderr, "Guest key workload failed: return=%d high_key=%d\n", rc,
            s->high_key);
  }
  REQUIRE(!rc && !s->leave(s->token, s->ticket));
  if (s->check_high_keys) {
    /* A fresh calloc can use an arena without creating a tcache. */
    s->heap_before_finish = s->heap_state();
    REQUIRE(s->heap_before_finish == 2 || s->heap_before_finish == 3);
  }

  REQUIRE(s->finish(s->token, s->ticket) == (s->poison ? ENOTSUP : 0));
  REQUIRE(!s->invalid && s->sequence == 21 && s->key_calls == 2);
  REQUIRE(s->compat_calls == s->check_compat);
  if (s->check_high_keys) {
    s->heap_after_finish = s->heap_state();
    REQUIRE(s->high_key_calls == 2);
    if (s->poison) {
      REQUIRE(s->heap_after_finish == 2 || s->heap_after_finish == 3);
    } else {
      REQUIRE(s->heap_after_finish == 4);
    }
  }
  draining = 1;
  REQUIRE(!raise(SIGWINCH) && signal_hits == 2);
  REQUIRE(s->enter(s->token, s->ticket) == EBUSY &&
          s->finish(s->token, s->ticket) == EBUSY);
  REQUIRE(!sigaltstack(NULL, &alt_after));
  REQUIRE(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &mask_after,
                   sizeof mask_after));
  REQUIRE(alt_before.ss_sp == alt_after.ss_sp &&
          alt_before.ss_size == alt_after.ss_size &&
          alt_before.ss_flags == alt_after.ss_flags &&
          mask_before == mask_after && pthread_self() == host_self &&
          (uintptr_t)__builtin_thread_pointer() == s->physical &&
          host_tls == 123 && pthread_getspecific(host_key) == s);
  atomic_fetch_add(&suite.drained[wave], 1);
  wait_for(&suite.live_checked, wave + 1);
  return NULL;
}

int main(int argc, char **arguments) {
  const char *mode = argc > 1 ? arguments[1] : "";
  int keys_poison = !strcmp(mode, "keys-poison");
  suite.poison = keys_poison || !strcmp(mode, "poison");
  suite.check_compat = !strcmp(mode, "compat");
  suite.check_high_keys =
      suite.check_compat || keys_poison || !strcmp(mode, "keys");
  REQUIRE(argc == 1 || (argc == 2 && (suite.poison || suite.check_high_keys)));
  const int waves = suite.poison ? 1 : WAVES;
  struct sigaction saved, action = {.sa_handler = interrupt};
  REQUIRE(!sigaction(SIGWINCH, &action, &saved));
  REQUIRE(!pthread_key_create(&host_key, host_key_dtor));
  char arg[32];
  snprintf(arg, sizeof arg, "%lx", (unsigned long)&suite);
  char *argv[] = {"./ld-linux-aarch64.so.1", "--library-path", ".", "./owner",
                  arg};
  size_t size = 2 * 1024 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(stack != MAP_FAILED);
  struct gw_bootstrap_image image = gw_bootstrap_map(argv[0]);
  void *sp = gw_bootstrap_stack(image, stack, size, argv, 5);
  REQUIRE(launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                           CLONE_THREAD | CLONE_SYSVSEM,
                       sp, image.entry) > 0);
  for (int w = 0; w < waves; ++w) {
    pthread_t threads[WIDTH];
    for (int i = 0; i < WIDTH; ++i) {
      suite.calls[w][i].host_key_value = w;
      suite.calls[w][i].poison = suite.poison;
      suite.calls[w][i].check_high_keys = suite.check_high_keys;
      suite.calls[w][i].check_compat = suite.check_compat;
      REQUIRE(!pthread_create(&threads[i], NULL, run, &suite.calls[w][i]));
    }
    for (int i = 0; i < WIDTH; ++i) {
      REQUIRE(!pthread_join(threads[i], NULL));
    }
    atomic_store(&suite.joined, w + 1);
    wait_for(&suite.done, w + 1);
  }
  wait_for(&suite.done, waves + 1);
  REQUIRE(atomic_load(&host_dtors) == waves * WIDTH);
  REQUIRE(!sigaction(SIGWINCH, &saved, NULL) && !pthread_key_delete(host_key));
  printf(
      "LIFETIME PASS carriers=%d slots=%d cxx_dtors=%d key_dtors=%d "
      "host_key_dtors=%d signals=%d\n",
      waves * WIDTH, WIDTH, waves * WIDTH * 2, waves * WIDTH * 2,
      atomic_load(&host_dtors), waves * WIDTH * 2);
  if (suite.poison) {
    puts("UNSUPPORTED_DTOR rejected=1 registrations_retained=2");
  }
  if (suite.check_compat) {
    printf("GNU_COMPAT PASS carriers=%d native_joined=%d\n", waves * WIDTH,
           waves * WIDTH);
  }
  if (suite.check_high_keys) {
    int before = 0, after = 0;
    for (int w = 0; w < waves; ++w) {
      for (int i = 0; i < WIDTH; ++i) {
        before |= 1 << suite.calls[w][i].heap_before_finish;
        after |= 1 << suite.calls[w][i].heap_after_finish;
      }
    }
    printf(
        "HIGH_KEYS PASS carriers=%d highest=%d high_dtors=%d "
        "heap_before_mask=%#x heap_after_mask=%#x\n",
        waves * WIDTH, suite.calls[0][0].high_key, waves * WIDTH * 2, before,
        after);
  }
  fflush(stdout);
  _exit(0);
}
