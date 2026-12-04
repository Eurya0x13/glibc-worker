#define _GNU_SOURCE
#include "probe.h"
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

extern void gw_art_window(_Atomic uint64_t *, _Atomic int *);
extern char gw_art_loop_begin[], gw_art_loop_end[];
static locale_t c_locale;
static void *(*ie_address)(void);
static void *(*exception_globals)(void);
static uint64_t (*hash)(const void *, size_t, uint64_t);
typedef int (*alloc_fn)(void *, size_t, void **, void **, void **);
typedef int (*register_fn)(uintptr_t, void *, int);

static int valid_event_tls(struct carrier *c) {
  return physical_tp() == c->physical &&
         (uintptr_t)pthread_self() == c->token &&
         (uintptr_t)__errno_location() == c->guest_errno && errno == 101 &&
         (uintptr_t)exception_globals() == c->cxx_tls;
}

/* Called directly on two Java threads. The volatile asm in physical_tp reads
 * the register at each observation, including after the synchronous fault. */
static int run(struct probe *p, int i) {
  struct carrier *c = &p->carrier[i];
  c->guest_tp = physical_tp();
  c->guest_self = (uintptr_t)pthread_self();
  c->guest_errno = (uintptr_t)__errno_location();
  if (c->guest_tp != c->physical || c->guest_self != c->token ||
      c->guest_errno != c->logical + p->errno_offset || errno != 0) {
    return 1;
  }

  c->cxx_tls = (uintptr_t)exception_globals();
  if (c->cxx_tls != c->logical + p->cxx_offset ||
      c->cxx_tls == c->physical + p->cxx_offset) {
    return 7;
  }

  c->ie_address = (uintptr_t)ie_address();
  if (c->ie_address != c->physical + p->ie_offset ||
      c->ie_address == c->logical + p->ie_offset) {
    return 10;
  }

  char *end;
  long value = strtol_l("999999999999999999999999999999", &end, 10, c_locale);
  c->written_errno = errno;
  if (value != LONG_MAX || *end || errno != ERANGE) {
    return 2;
  }
  errno = 101 + i;
  atomic_store(&p->errno_written[i], 1);
  while (!atomic_load(&p->errno_written[1 - i])) {
    if (atomic_load(&p->cancelled)) {
      return 8;
    }
    __asm__ volatile("yield");
  }

  if (i == 0) {
    p->pre_fault_errno = *c->host_errno_addr;
    p->actual_page = hash(p->fault_page, p->page_size, 0);
    p->post_fault_errno = *c->host_errno_addr;
    if (p->actual_page != p->expected_page) {
      return 3;
    }
    atomic_store(&p->sampling, 1);
    for (int n = 0; n < MAX_HASH_ROUNDS; n++) {
      p->actual_sample = hash(p->sample, HASH_BYTES, 0);
      if (p->actual_sample != p->expected_sample) {
        return 4;
      }
      if (atomic_load(&p->sampled)) {
        break;
      }
    }
    if (!atomic_load(&p->sampled)) {
      return 5;
    }
    if (p->window.enabled) {
      while (!atomic_load(&p->signal_sender_done)) {
        __asm__ volatile("yield");
      }
      gw_art_window(&p->window.progress, &p->window.release);
      p->window.tls_before_java = valid_event_tls(c);
      if (!p->window.tls_before_java) {
        return 11;
      }
    }
    p->java_result = p->java(c->callback_arg);
    if (p->window.enabled) {
      p->window.tls_after_java = valid_event_tls(c);
      if (!p->window.tls_after_java) {
        return 12;
      }
    }
    if (p->java_result != 42) {
      return 9;
    }
  }

  c->returned_tp = physical_tp();
  c->final_errno = errno;
  return c->returned_tp == c->physical && c->final_errno == 101 + i &&
                 (uintptr_t)pthread_self() == c->token
             ? 0
             : 6;
}

static void stop(struct probe *p, const char *detail) {
  snprintf(p->error, sizeof p->error, "%s", detail);
  atomic_store(&p->ready, -1);
  atomic_store(&p->registered, -1);
  for (;;) {
    pause();
  }
}

int main(int argc, char **argv) {
  if (argc != 2) {
    _exit(2);
  }
  struct probe *p = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  void *module = dlopen(p->module, RTLD_LOCAL | RTLD_NOW);
  if (!module) {
    stop(p, dlerror());
  }
  void *snappy = dlopen(p->snappy, RTLD_LOCAL | RTLD_NOW);
  if (!snappy) {
    stop(p, dlerror());
  }
  void *ie = dlopen(p->ie, RTLD_LOCAL | RTLD_NOW);
  if (!ie || !(ie_address = dlsym(ie, "initial_exec_address"))) {
    stop(p, "initial-exec control");
  }
  p->ie_offset = (intptr_t)((uintptr_t)ie_address() - physical_tp());
  exception_globals = dlsym(snappy, "__cxa_get_globals_fast");
  c_locale = newlocale(LC_ALL_MASK, "C", NULL);
  if (!exception_globals || !c_locale) {
    stop(p, "Snappy C++ TLS getter or GNU C locale");
  }
  p->cxx_offset = (intptr_t)((uintptr_t)exception_globals() - physical_tp());
  hash = dlsym(module, "XXH64");
  alloc_fn alloc = (alloc_fn)dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  register_fn bind = (register_fn)dlsym(RTLD_DEFAULT, "__gw_trial_register");
  uint64_t (*ticket)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  int (*reap)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_reap");
  if (ticket) {
    p->enter = dlsym(RTLD_DEFAULT, "__gw_trial_enter");
    p->leave = dlsym(RTLD_DEFAULT, "__gw_trial_leave");
    p->finish = dlsym(RTLD_DEFAULT, "__gw_trial_finish");
    if (!reap || !p->enter || !p->leave || !p->finish) {
      stop(p, "incomplete lifetime ABI");
    }
  }
  if (!hash || !alloc || !bind ||
      hash("", 0, 0) != UINT64_C(0xef46db3751d8e999)) {
    stop(p, "GNU exports or empty xxHash64 oracle");
  }

  Dl_info libc_info;
  if (!dladdr(dlsym(RTLD_DEFAULT, "pthread_self"), &libc_info)) {
    stop(p, "libc extent");
  }
  p->libc_base = (uintptr_t)libc_info.dli_fbase;
  p->jni_hash = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64BB");
  if (!p->jni_hash) {
    stop(p, "pinned GNU JNI export");
  }
  p->hash_entry = (uintptr_t)hash;
  p->expected_page = hash(p->sample, p->page_size, 0);
  p->expected_sample = hash(p->sample, HASH_BYTES, 0);
  p->errno_offset = (intptr_t)((uintptr_t)__errno_location() - physical_tp());
  p->window.begin = (uintptr_t)gw_art_loop_begin;
  p->window.end = (uintptr_t)gw_art_loop_end;
  p->run = run;
  atomic_store(&p->ready, 1);

  for (int i = 0; i < CARRIERS; i++) {
    struct carrier *c = &p->carrier[i];
    while (!atomic_load(&c->announced)) {
      usleep(1000);
    }
    size_t size = 256 * 1024;
    void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void *token, *tp, *top;
    if (memory == MAP_FAILED || alloc(memory, size, &token, &tp, &top) ||
        bind(c->physical, token, c->tid)) {
      stop(p, "NPTL descriptor allocation or registration");
    }
    c->allocation = memory;
    c->ticket = ticket ? ticket(token) : 0;
    if (ticket && !c->ticket) {
      stop(p, "admission ticket");
    }
    c->token = (uintptr_t)token;
    c->logical = (uintptr_t)tp;
  }
  atomic_store(&p->registered, 1);

  if (ticket) {
    while (!atomic_load(&p->retire)) {
      usleep(1000);
    }
    for (int i = 0; i < CARRIERS; i++) {
      struct carrier *c = &p->carrier[i];
      int rc = EBUSY;
      for (int n = 0; n < 3000 && rc == EBUSY; n++) {
        rc = reap((void *)c->token, c->ticket);
        if (rc == EBUSY) {
          usleep(1000);
        }
      }
      if (rc || munmap(c->allocation, 256 * 1024)) {
        atomic_store(&p->reaped, -1);
        stop(p, "GNU carrier reap");
      }
    }
    atomic_store(&p->reaped, 1);
  }
  /* The owner and GNU loader remain process-pinned. */
  for (;;) {
    pause();
  }
}
