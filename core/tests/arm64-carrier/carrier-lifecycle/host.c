#define _GNU_SOURCE
#include "protocol.h"
#include "loader_image.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern long launch_guest(unsigned long, void *, void *);
static struct exchange e;
static pthread_barrier_t meeting;
static pthread_rwlock_t gate = PTHREAD_RWLOCK_INITIALIZER;
static _Thread_local volatile int bionic_value;
static int busy, reads, reused;
static int initial_growths;

static void fail(const char *where, int value) {
  fprintf(stderr, "FAIL %s (%d)\n", where, value);
  _Exit(2);
}

static void check_zero(int rc, const char *where) {
  if (rc) {
    fail(where, rc);
  }
}

static void sync_threads(void) {
  int rc = pthread_barrier_wait(&meeting);
  if (rc != PTHREAD_BARRIER_SERIAL_THREAD) {
    check_zero(rc, "barrier");
  }
}

static int submit(enum operation op, int wait) {
  int rc =
      wait ? pthread_rwlock_wrlock(&gate) : pthread_rwlock_trywrlock(&gate);
  if (rc) {
    return rc;
  }
  e.operation = op;
  int seq = atomic_fetch_add(&e.command_sequence, 1) + 1;
  while (atomic_load(&e.completed) != seq) {
    usleep(200);
  }
  if (e.error) {
    fprintf(stderr, "operation=%d version=%d module=%zu\n", op, e.version,
            e.module_id);
    fail("GNU owner", e.error);
  }
  return pthread_rwlock_unlock(&gate);
}

static void owner_command(enum operation op) {
  check_zero(submit(op, 1), "owner command");
}

static void verify_capacity(void) {
  for (int i = 0; i < THREADS; i++) {
    const struct binding *b = &e.binding[i];
    if (e.wave == 0 && e.version == 0) {
      printf(
          "dtv_growth carrier=%d attached=%zu before=%zu modid=%zu after=%zu "
          "highest_pad_id=%zu\n",
          i, b->attached_capacity, b->capacity_before, e.module_id,
          b->capacity_after, e.highest_pad_id);
      if (b->attached_capacity != b->capacity_before ||
          b->capacity_before >= e.module_id ||
          b->capacity_after <= b->capacity_before) {
        fail("first preparation did not grow DTV", i);
      }
      initial_growths++;
    }
    if (!b->capacity_before || b->capacity_after < e.module_id ||
        b->capacity_after < b->capacity_before) {
      fail("prepared DTV capacity", i);
    }
  }
}

static void hold_inside_module(void) {
  sync_threads(); /* All carrier instruction streams have entered the module. */
  sync_threads(); /* Coordinator has tried the actual close path. */
}

static void *carrier(void *arg) {
  const int i = (int)(uintptr_t)arg;
  struct binding *b = &e.binding[i];
  b->physical = hardware_tp();
  b->tid = gettid();
  bionic_value = 600 + i;
  sync_threads();
  for (int v = 0; v < VERSIONS; v++) {
    sync_threads(); /* The owner has resolved and published this generation. */
    check_zero(pthread_rwlock_rdlock(&gate), "enter");
    check_zero(e.enter(b->token, b->ticket), "lifetime enter");
    check_zero(e.check(b->physical, e.module_id), "admit generation");
#ifdef GW_CHECK_STREAM_HEAP
    int before = e.heap_state();
    if (before != (v == 0 || !STREAMING ? 0 : 3)) {
      fail("heap state before call", before);
    }
    if (v == 0) {
      b->fresh++;
    }
#endif
#ifdef GW_CHECK_C_LOCALE
    volatile int *local_errno = &errno;
    *local_errno = 700 + i;
    check_zero(e.locale_probe(e.c_locale, 1, 810 + i),
               "Guest strtol/uselocale");
    if (*local_errno != 700 + i || bionic_value != 600 + i ||
        hardware_tp() != b->physical) {
      fail("Host state after GNU strtol", i);
    }
    b->locale_calls++;
#endif
    unsigned char *slot = e.get[0]();
    if (!slot || slot != e.get[1]() || slot != e.get[2]() ||
        (uintptr_t)slot % 128 || slot[0] != (v ? 79 : 37) || slot[1] ||
        slot[262143] || e.self() != (uintptr_t)b->token) {
      fail("TLS initialization", i);
    }
    b->last_address = (uintptr_t)slot;
    sync_threads();
    uintptr_t peer = e.binding[1 - i].last_address;
    uintptr_t distance = b->last_address < peer ? peer - b->last_address
                                                : b->last_address - peer;
    if (distance < 262144) {
      fail("overlapping TLS allocations", i);
    }
    sync_threads(); /* Both readers established disjointness before either
                       writes. */
    slot[0] = 90 + i;
    slot[1] = 23 + v;
    slot[262143] = 19 + i;
    if (e.visit(hold_inside_module) != 90 + i) {
      fail("resumed module frame", i);
    }
#ifdef GW_CHECK_STREAM_HEAP
    int after = e.heap_state();
    if (after != (STREAMING ? 3 : 0)) {
      fail("heap state after call", after);
    }
    b->ready++;
#endif
    if (slot[0] != 90 + i || slot[1] != 23 + v || slot[262143] != 19 + i ||
        slot != e.get[2]() ||
        e.binding[1 - i].last_address == b->last_address ||
        bionic_value != 600 + i || hardware_tp() != b->physical) {
      fail("TLS isolation", i);
    }
    check_zero(e.leave(b->token, b->ticket), "lifetime leave");
    check_zero(pthread_rwlock_unlock(&gate), "leave");
    sync_threads();
  }
  sync_threads(); /* No frame is active and both late DSOs are now closed. */
  check_zero(pthread_rwlock_rdlock(&gate), "begin finish");
  check_zero(e.finish(b->token, b->ticket), "finish on bionic carrier");
#ifdef GW_CHECK_STREAM_HEAP
  int after_finish = e.heap_state();
  if (after_finish != 4) {
    fail("heap state after retirement", after_finish);
  }
  b->retired++;
#endif
  if (hardware_tp() != b->physical || bionic_value != 600 + i) {
    fail("bionic state on exit", i);
  }
  check_zero(pthread_rwlock_unlock(&gate), "end finish");
  return NULL;
}

static void boot(void) {
  char dir[PATH_MAX], loader[PATH_MAX], owner[PATH_MAX], address[32];
  if (!getcwd(dir, sizeof dir) ||
      snprintf(loader, sizeof loader, "%s/ld-linux-aarch64.so.1", dir) >=
          (int)sizeof loader ||
      snprintf(owner, sizeof owner, "%s/owner", dir) >= (int)sizeof owner) {
    fail("paths", errno);
  }
  snprintf(address, sizeof address, "%lx", (unsigned long)&e);
  char *av[] = {loader, "--library-path", dir, owner, address};
  struct gw_bootstrap_image image = gw_bootstrap_map(loader);
  size_t size = 2 * 1024 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    fail("owner stack", errno);
  }
  void *sp = gw_bootstrap_stack(image, stack, size, av, 5);
  if (launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM,
                   sp, image.entry) <= 0) {
    fail("owner clone", errno);
  }
  while (!atomic_load(&e.ready)) {
    usleep(200);
  }
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  alarm(40);
  boot();
#ifdef GW_CHECK_STREAM_HEAP
  if (e.heap_state() != -EPERM) {
    fail("unregistered Host heap observer", 0);
  }
#endif
  check_zero(pthread_barrier_init(&meeting, NULL, THREADS + 1), "barrier init");
  for (int wave = 0; wave < WAVES; wave++) {
    e.wave = wave;
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; i++) {
      check_zero(
          pthread_create(&threads[i], NULL, carrier, (void *)(uintptr_t)i),
          "bionic create");
    }
    sync_threads();
    owner_command(ATTACH);
    size_t first_id = 0;
    for (int version = 0; version < VERSIONS; version++) {
      e.version = version;
      owner_command(LOAD);
      verify_capacity();
      if (e.prepare(e.binding[0].physical, e.module_id) != EPERM) {
        fail("foreign owner preparation", 0);
      }
      if (version == 0) {
        first_id = e.module_id;
      } else if (e.module_id == first_id) {
        reused++;
      }
      sync_threads();
      sync_threads();
      sync_threads();
      sync_threads();
      int seq = atomic_load(&e.command_sequence), count = e.unloaded;
      if (submit(UNLOAD, 0) != EBUSY ||
          seq != atomic_load(&e.command_sequence) || count != e.unloaded) {
        fail("live unload exclusion", 0);
      }
      busy++;
      sync_threads();
      sync_threads();
      reads += THREADS;
      owner_command(UNLOAD);
    }
    sync_threads();
    for (int i = 0; i < THREADS; i++) {
      check_zero(pthread_join(threads[i], NULL), "bionic join");
    }
    owner_command(DETACH);
  }
  check_zero(pthread_barrier_destroy(&meeting), "barrier destroy");
  printf(
      "waves=%d carriers=%d module_reuse=%d three_tls_forms=%d prepare=%d "
      "rejected_cold=%d blocked_live_unloads=%d actual_unloads=%d\n",
      WAVES, WAVES * THREADS, reused, reads, e.preparations,
      e.unprepared_rejections, busy, e.unloaded);
  if (reused != WAVES || reads != WAVES * THREADS * VERSIONS ||
      e.preparations != reads || e.unprepared_rejections != reads ||
      busy != WAVES * VERSIONS || e.unloaded != busy) {
    fail("totals", 0);
  }
  printf("dtv_growths=%d pads_opened=%d pads_closed=%d\n", initial_growths,
         e.pads_opened, e.pads_closed);
  if (initial_growths != THREADS || e.pads_opened != GW_TRIAL_PAD_MODULES ||
      e.pads_closed != e.pads_opened) {
    fail("DTV growth totals", 0);
  }
#ifdef GW_CHECK_C_LOCALE
  unsigned int calls = 0;
  for (int i = 0; i < THREADS; i++) {
    calls += e.binding[i].locale_calls;
  }
  if (calls != WAVES * THREADS * VERSIONS) {
    fail("locale calls", calls);
  }
  printf("gnu_locale_owner=%d gnu_locale_carrier=%u\n", WAVES * VERSIONS,
         calls);
#endif
#ifdef GW_CHECK_STREAM_HEAP
  int fresh = 0, ready = 0, retired = 0;
  for (int i = 0; i < THREADS; i++) {
    fresh += e.binding[i].fresh;
    ready += e.binding[i].ready;
    retired += e.binding[i].retired;
  }
  if (fresh != WAVES * THREADS || ready != fresh * VERSIONS ||
      retired != fresh) {
    fail("heap lifecycle totals", 0);
  }
  printf("heap_fresh=%d heap_calls=%d heap_retired=%d states=0/%d/4\n", fresh,
         ready, retired, STREAMING ? 3 : 0);
#endif
  puts("RESULT=PASS");
  _Exit(0);
}
