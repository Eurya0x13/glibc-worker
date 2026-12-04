#define _GNU_SOURCE
#include "shared.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define REQUIRE(x)                               \
  do {                                           \
    if (!(x)) {                                  \
      dprintf(2, "owner:%d %s\n", __LINE__, #x); \
      _Exit(3);                                  \
    }                                            \
  } while (0)

static void wait_count(_Atomic int *state, int value) {
  while (atomic_load(state) < value) {
    usleep(100);
  }
}

static locale_t make_locale(void) {
  char path[PATH_MAX];
  REQUIRE(getcwd(path, sizeof path));
  size_t used = strlen(path);
  REQUIRE(sizeof path - used > sizeof "/locale");
  memcpy(path + used, "/locale", sizeof "/locale");
  REQUIRE(!setenv("LOCPATH", path, 1));
  locale_t utf8 = newlocale(LC_ALL_MASK, "C.utf8", NULL);
  REQUIRE(utf8);
  return utf8;
}

int main(int argc, char **argv) {
  REQUIRE(argc == 2);
  struct suite *p = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  void *module = dlopen("./dtors.so", RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    dprintf(2, "dlopen: %s\n", dlerror());
  }
  REQUIRE(module);
  p->run = dlsym(module, "life_run");
  void *(*symbol)(void) = dlsym(module, "life_dso_symbol");
  void (*key_dtor)(void *) = dlsym(module, "life_key_dtor");
  void (*high_key_dtor)(void *) = dlsym(module, "life_high_key_dtor");
  int (*heap_state)(void) = dlsym(RTLD_DEFAULT, "__gw_trial_heap_state");
  int (*prepare)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_prepare_dso");
  int (*release)(void) = dlsym(RTLD_DEFAULT, "__gw_trial_release_dso");
  int (*alloc)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  uint64_t (*ticket)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  int (*enter)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_enter");
  int (*leave)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_leave");
  int (*finish)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_finish");
  int (*reap)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_reap");
  REQUIRE(symbol && p->run && key_dtor && prepare && release && alloc && bind &&
          ticket && enter && leave && finish && reap);
  REQUIRE(!prepare(symbol()));
  locale_t utf8 = p->check_compat ? make_locale() : NULL;
  pthread_key_t keys[PTHREAD_KEYS_MAX];
  unsigned count = p->check_high_keys ? PTHREAD_KEYS_MAX : 40;
  if (p->check_high_keys) {
    REQUIRE(high_key_dtor && heap_state);
  }
  for (unsigned k = 0; k < count; ++k) {
    void (*dtor)(void *) =
        p->check_high_keys && k != 0 ? high_key_dtor : key_dtor;
    REQUIRE(!pthread_key_create(&keys[k], dtor));
  }
  REQUIRE(keys[0] < 32 && keys[39] >= 32);
  if (p->check_high_keys) {
    REQUIRE(keys[count - 1] == PTHREAD_KEYS_MAX - 1);
  }

  int waves = p->poison ? 1 : WAVES;
  uint64_t last = 0;
  for (int w = 0; w < waves; ++w) {
    void *memory[WIDTH];
    const size_t size = 256 * 1024;
    wait_count(&p->ready[w], WIDTH);
    for (int i = 0; i < WIDTH; ++i) {
      struct sample *s = &p->calls[w][i];
      s->enter = enter;
      s->leave = leave;
      s->finish = finish;
      s->key = keys[0];
      s->high_key = keys[count - 1];
      s->clear_key = keys[39];
      s->heap_state = heap_state;
      s->test_locale = utf8;
      memory[i] = mmap(NULL, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      void *logical, *sp;
      REQUIRE(memory[i] != MAP_FAILED &&
              !alloc(memory[i], size, &s->token, &logical, &sp));
      REQUIRE(!bind(s->physical, s->token, s->tid));
      s->ticket = ticket(s->token);
      REQUIRE(s->ticket > last);
      last = s->ticket;
      REQUIRE(reap(s->token, s->ticket) == EBUSY);
    }
    REQUIRE(release() == EBUSY);
    atomic_store(&p->bound, w + 1);

    wait_count(&p->drained[w], WIDTH);
    for (int i = 0; i < WIDTH; ++i) {
      struct sample *s = &p->calls[w][i];
      REQUIRE(reap(s->token, s->ticket) == EBUSY);
    }
    atomic_store(&p->live_checked, w + 1);
    wait_count(&p->joined, w + 1);
    for (int i = 0; i < WIDTH; ++i) {
      struct sample *s = &p->calls[w][i];
      REQUIRE(reap(s->token, s->ticket - 1) == ESRCH);
      if (p->poison) {
        REQUIRE(reap(s->token, s->ticket) == EBUSY);
        continue;
      }
      /* A successful pthread_join may precede final kernel PID removal. */
      int status = EBUSY;
      for (int n = 0; n < 1000 && status == EBUSY; ++n) {
        status = reap(s->token, s->ticket);
        if (status == EBUSY) {
          usleep(1000);
        }
      }
      REQUIRE(!status);
      REQUIRE(reap(s->token, s->ticket) == ESRCH);
      REQUIRE(!munmap(memory[i], size));
    }
    atomic_store(&p->done, w + 1);
  }
  for (unsigned k = 0; k < count; ++k) {
    REQUIRE(!pthread_key_delete(keys[k]));
  }
  if (utf8) {
    REQUIRE(uselocale(NULL) == LC_GLOBAL_LOCALE);
    freelocale(utf8);
  }
  if (p->poison) {
    REQUIRE(release() == EBUSY);
  } else {
    REQUIRE(!release() && !dlclose(module));
    REQUIRE(!dlopen("./dtors.so", RTLD_NOW | RTLD_NOLOAD));
  }
  atomic_store(&p->done, waves + 1);
  for (;;) {
    pause();
  }
}
