#define _GNU_SOURCE
#include "shared.h"
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static void require(int condition, const char *where) {
  if (!condition) {
    fprintf(stderr, "GNU owner failure at %s\n", where);
    _Exit(3);
  }
}

static void *idle(void *arg) {
  return arg;
}

static int probe_guards(void) {
  pthread_t thread;
  timer_t timer;
  struct sigevent event = {.sigev_notify = SIGEV_THREAD};
  return pthread_create(&thread, NULL, idle, NULL) == ENOTSUP &&
         pthread_cancel(pthread_self()) == ENOTSUP &&
         timer_create(CLOCK_MONOTONIC, &event, &timer) == -1 &&
         errno == ENOTSUP && setresuid((uid_t)-1, (uid_t)-1, (uid_t)-1) == -1 &&
         errno == ENOTSUP;
}

static void late_module(struct shared *p) {
  void *mod = dlopen("./late.so", RTLD_LOCAL | RTLD_NOW);
  require(mod != NULL, "late dlopen");
  struct link_map *map;
  size_t id;
  require(!dlinfo(mod, RTLD_DI_LINKMAP, &map) &&
              !dlinfo(mod, RTLD_DI_TLS_MODID, &id) && id,
          "late TLS module ID");
  void *ld_symbol = dlsym(RTLD_DEFAULT, "_dl_allocate_tls");
  Dl_info ld;
  require(ld_symbol && dladdr(ld_symbol, &ld), "GNU loader address");
  uintptr_t entry = *(uintptr_t *)(map->l_addr + LATE_DESC_RVA);
  p->dynamic = entry == (uintptr_t)ld.dli_fbase + DYNAMIC_RVA;
  unsigned char *(*region)(void) = dlsym(mod, "late_region");
  require(p->dynamic && region && region()[0] == 13,
          "dynamic TLS owner first access");
  region()[1] = 91;
  void *data = NULL;
  require(region()[1] == 91 && !dlinfo(mod, RTLD_DI_TLS_DATA, &data) &&
              data == region(),
          "dynamic DTV slot after allocation");

  require(!dlclose(mod), "late dlclose");
  p->close_ok = !dlopen("./late.so", RTLD_LOCAL | RTLD_NOLOAD | RTLD_NOW);
}

int main(int argc, char **argv) {
  require(argc == 2, "arguments");
  struct shared *p = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  void *mod = dlopen("./early.so", RTLD_NOW | RTLD_LOCAL);
  require(mod != NULL, "early dlopen");
  p->cell = dlsym(mod, "guest_cell");
  p->guest_self = dlsym(RTLD_DEFAULT, "pthread_self");
  int (*alloc)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  require(p->cell && p->guest_self && alloc && bind, "GNU API");
  p->owner_tp = physical();
  p->offset = (intptr_t)((uintptr_t)p->cell() - physical());
  atomic_store(&p->phase, 1);

  for (int i = 0; i < 2; i++) {
    struct carrier *c = &p->c[i];
    while (!atomic_load(&c->ready)) {
      usleep(500);
    }
    const size_t size = 256 * 1024;
    void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *token, *tp, *top;
    require(mem != MAP_FAILED && !alloc(mem, size, &token, &tp, &top) &&
                !bind(c->physical, token, c->tid),
            "NPTL carrier");
    c->token = (uintptr_t)token;
    c->logical = (uintptr_t)tp;
  }
  atomic_store(&p->phase, 2);
  while (!atomic_load(&p->registers_done)) {
    usleep(500);
  }
  late_module(p);
  p->guards_ok = !p->guarded || probe_guards();

  struct sigaction old, action = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
  action.sa_sigaction = dlsym(mod, "guest_notification");
  sigemptyset(&action.sa_mask);
  sigaddset(&action.sa_mask, SIGUSR1);
  require(action.sa_sigaction && !sigaction(SIGWINCH, NULL, &old) &&
              old.sa_handler == SIG_DFL && !sigaction(SIGWINCH, &action, NULL),
          "dedicated test's SIGWINCH registration");
  atomic_store(&p->phase, 3);
  while (!atomic_load(&p->exercise_done)) {
    usleep(500);
  }
  require(!sigaction(SIGWINCH, &old, NULL), "restore SIGWINCH");
  require(p->cell()->value == 19 && p->cell()->seen == 0,
          "GNU owner cell isolated");
  atomic_store(&p->phase, 4);
  for (;;) {
    pause();
  }
}
