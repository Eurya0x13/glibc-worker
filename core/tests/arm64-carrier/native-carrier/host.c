#define _GNU_SOURCE
#include "shared.h"
#include "dispositions.h"
#include "loader_image.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

static struct shared p;
static _Thread_local volatile int host_cell = 7;
static volatile sig_atomic_t sentinel_hits;

static void owned_signal(int n) {
  sentinel_hits = n;
}

extern long launch_guest(unsigned long, void *, void *);

static void require(int ok, const char *where) {
  if (!ok) {
    fprintf(stderr, "Host failure at %s errno=%d\n", where, errno);
    _Exit(2);
  }
}

static void wait_phase(int phase) {
  for (int i = 0; i < 10000; i++) {
    if (atomic_load(&p.phase) == phase) {
      return;
    }
    usleep(1000);
  }
  require(0, "owner phase timeout");
}

static int mask_and_stack(uint64_t *mask, stack_t *stack) {
  return syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, mask, sizeof *mask) ==
             0 &&
         !sigaltstack(NULL, stack);
}

static void *carrier(void *arg) {
  struct carrier *c = arg;
  c->physical = physical();
  c->tid = gettid();
  c->host_address = (uintptr_t)&host_cell;
  host_cell = 700 + c->index;
  atomic_store(&c->ready, 1);
  while (!atomic_load(&p.carrier_go)) {
    usleep(500);
  }

  uint64_t mask_before, mask_after;
  stack_t original_stack, alt_before, alt_after;
  const size_t size = 128 * 1024;
  void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  stack_t installed = {.ss_sp = memory, .ss_size = size};
  require(memory != MAP_FAILED && !sigaltstack(&installed, &original_stack),
          "install per-carrier altstack");
  require(mask_and_stack(&mask_before, &alt_before) &&
              !(mask_before & (UINT64_C(1) << (SIGWINCH - 1))),
          "eligible target");
  struct cell *cell = p.cell();
  c->address = (uintptr_t)cell;
  require(c->address == c->logical + p.offset &&
              c->address != c->host_address && c->physical != c->logical &&
              p.guest_self() == c->token && cell->value == 19 &&
              cell->seen == 0,
          "initial TLS");
  cell->value = 800 + c->index;
  atomic_store(&p.written[c->index], 1);
  while (!atomic_load(&p.written[1 - c->index])) {
    sched_yield();
  }
  require(!pthread_kill(pthread_self(), SIGWINCH), "targeted signal");

  require(
      mask_and_stack(&mask_after, &alt_after) && mask_before == mask_after &&
          alt_before.ss_sp == alt_after.ss_sp &&
          alt_before.ss_size == alt_after.ss_size &&
          alt_before.ss_flags == alt_after.ss_flags && cell->seen == SIGWINCH &&
          cell->value == 800 + c->index && host_cell == 700 + c->index &&
          physical() == c->physical && p.cell() == cell,
      "carrier state after signal");
  uintptr_t handler_sp = atomic_load(&cell->handler_sp);
  c->on_altstack = handler_sp - (uintptr_t)memory < size;
  require(c->on_altstack && cell->handler_mask &&
              !sigaltstack(&original_stack, NULL) && !munmap(memory, size),
          "on-stack handler, mask and native stack restoration");
  c->observed_host = host_cell;
  c->observed_guest = cell->value;
  c->observed_signal = cell->seen;
  c->status = 1;
  return NULL;
}

int main(int argc, char **argv) {
  int preowned = argc == 3 && !strcmp(argv[2], "preowned64");
  require((argc == 2 || preowned) &&
              (!strcmp(argv[1], "baseline") || !strcmp(argv[1], "guarded")),
          "expected baseline or guarded");
  alarm(25);
  setvbuf(stdout, NULL, _IONBF, 0);
  p.guarded = !strcmp(argv[1], "guarded");
  char dir[PATH_MAX], loader[PATH_MAX], owner[PATH_MAX], address[32];
  require(getcwd(dir, sizeof dir) != NULL, "cwd");
  require(
      snprintf(loader, sizeof loader, "%s/ld-linux-aarch64.so.1", dir) <
              (int)sizeof loader &&
          snprintf(owner, sizeof owner, "%s/owner", dir) < (int)sizeof owner,
      "paths");
  snprintf(address, sizeof address, "%" PRIxPTR, (uintptr_t)&p);
  char *av[] = {loader, "--library-path", dir, owner, address};
  struct action_snapshot original, loaded, adopted, registered, restored;
  if (preowned) {
    struct sigaction handler = {.sa_handler = owned_signal}, old;
    sigemptyset(&handler.sa_mask);
    require(!sigaction(64, NULL, &old) && old.sa_handler == SIG_DFL &&
                !sigaction(64, &handler, NULL),
            "install synthetic owner of 64");
  }
  require(!snapshot(&original), "initial signals");
  struct gw_bootstrap_image image = gw_bootstrap_map(loader);
  size_t size = 2 * 1024 * 1024;
  void *stack = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  require(stack != MAP_FAILED, "owner stack");
  void *sp = gw_bootstrap_stack(image, stack, size, av, 5);
  require(launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                           CLONE_THREAD | CLONE_SYSVSEM,
                       sp, image.entry) > 0,
          "GNU launch");
  wait_phase(1);
  require(!snapshot(&loaded), "loaded signals");
  pthread_t threads[2];
  for (int i = 0; i < 2; i++) {
    p.c[i].index = i;
    require(!pthread_create(&threads[i], NULL, carrier, &p.c[i]),
            "Host pthread");
  }
  wait_phase(2);
  require(!snapshot(&adopted), "adopted signals");
  atomic_store(&p.registers_done, 1);
  wait_phase(3);
  require(!snapshot(&registered), "registered signals");
  atomic_store(&p.carrier_go, 1);
  for (int i = 0; i < 2; i++) {
    require(!pthread_join(threads[i], NULL), "Host join");
  }
  atomic_store(&p.exercise_done, 1);
  wait_phase(4);
  require(!snapshot(&restored), "restored signals");

  uint64_t init = difference(&original, &loaded),
           admission = difference(&loaded, &adopted);
  uint64_t optional = difference(&adopted, &registered),
           remaining = difference(&adopted, &restored);
  if (preowned && p.guarded) {
    require(!pthread_kill(pthread_self(), 64) && sentinel_hits == 64,
            "Host still receives 64");
  }
  printf("profile=%s preowned64=%d sentinel_hits=%d init=%016" PRIx64
         " admission=%016" PRIx64 " optional=%016" PRIx64
         " disposition_after_restore=%016" PRIx64
         " late_owner_dynamic=%d late_unload=%d guards=%s\n",
         argv[1], preowned, sentinel_hits, init, admission, optional, remaining,
         p.dynamic, p.close_ok,
         p.guarded ? (p.guards_ok ? "passed" : "failed") : "not-called");
  for (int i = 0; i < 2; i++) {
    printf("carrier=%d bionic_tp=%" PRIxPTR " gnu_tp=%" PRIxPTR
           " gnu_tls=%" PRIxPTR " bionic_tls=%" PRIxPTR
           " host_value=%d guest_value=%d received=%d on_altstack=%d ok=%d\n",
           i, p.c[i].physical, p.c[i].logical, p.c[i].address,
           p.c[i].host_address, p.c[i].observed_host, p.c[i].observed_guest,
           p.c[i].observed_signal, p.c[i].on_altstack, p.c[i].status);
  }
  require(!init && admission == (p.guarded ? 0 : UINT64_C(1) << 63) &&
              optional == (UINT64_C(1) << (SIGWINCH - 1)) && !remaining &&
              p.dynamic && p.close_ok && p.guards_ok &&
              p.c[0].address != p.c[1].address && p.c[0].status &&
              p.c[1].status,
          "final invariants");
  puts("RESULT=PASS");
  _Exit(0);
}
