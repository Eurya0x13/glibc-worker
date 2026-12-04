#define _GNU_SOURCE
#include "protocol.h"
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static const size_t stack_size = 256 * 1024;
static int (*allocate)(void *, size_t, void **, void **, void **);
static int (*bind)(uintptr_t, void *, int);
static int (*prepare)(uintptr_t, size_t);
static uint64_t (*ticket)(void *);
static int (*reap)(void *, uint64_t);
static void *module;
static void *pads[GW_TRIAL_PAD_MODULES];

/* The glibc 2.44 AArch64 tcbhead_t starts with dtv. Its dtv[-1]
   capacity cell occupies two machine words (sysdeps/generic/dl-dtv.h).
   Only the GNU owner reads this field, with both carriers quiescent. */
static size_t dtv_capacity(uintptr_t logical) {
  unsigned char *dtv;
  memcpy(&dtv, (const void *)logical, sizeof dtv);
  if (!dtv) {
    return 0;
  }

  size_t capacity;
  memcpy(&capacity, dtv - 2 * sizeof(uintptr_t), sizeof capacity);
  return capacity;
}

static int pin_pads(struct exchange *e) {
  for (int i = 0; i < GW_TRIAL_PAD_MODULES; i++) {
    char path[64];
    snprintf(path, sizeof path, "./pads/pad-%d.so", i);
    pads[i] = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!pads[i]) {
      fprintf(stderr, "dlopen %s: %s\n", path, dlerror());
      return ENOEXEC;
    }

    size_t id;
    if (dlinfo(pads[i], RTLD_DI_TLS_MODID, &id) || id <= e->highest_pad_id) {
      return ELIBBAD;
    }
    e->highest_pad_id = id;
    e->pads_opened++;
  }
  return 0;
}

static int unpin_pads(struct exchange *e) {
  for (int i = GW_TRIAL_PAD_MODULES - 1; i >= 0; i--) {
    if (dlclose(pads[i])) {
      return EBUSY;
    }
    pads[i] = NULL;
    e->pads_closed++;
  }
  return 0;
}

static void *symbol(void *scope, const char *name) {
  void *fn = dlsym(scope, name);
  if (!fn) {
    fprintf(stderr, "missing %s: %s\n", name, dlerror());
    _Exit(4);
  }
  return fn;
}

static int attach(struct exchange *e) {
  for (int i = 0; i < THREADS; i++) {
    struct binding *b = &e->binding[i];
    b->memory = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b->memory == MAP_FAILED) {
      return errno;
    }
    void *tp, *top;
    int err = allocate(b->memory, stack_size, &b->token, &tp, &top);
    if (err) {
      return err;
    }
    b->logical = (uintptr_t)tp;
    b->attached_capacity = dtv_capacity(b->logical);
    if (!b->attached_capacity) {
      return EPROTO;
    }
    err = bind(b->physical, b->token, b->tid);
    if (err) {
      return err;
    }
    b->ticket = ticket(b->token);
    if (!b->ticket) {
      return EPROTO;
    }
  }
  return 0;
}

static const char *module_name(int version) {
  return version == 0 ? "./first.so" : "./second.so";
}

static int load(struct exchange *e) {
  if (module) {
    return EBUSY;
  }
  if (e->wave == 0 && e->version == 0) {
    int err = pin_pads(e);
    if (err) {
      return err;
    }
  }
  module = dlopen(module_name(e->version), RTLD_NOW | RTLD_LOCAL);
  if (!module) {
    fprintf(stderr, "dlopen: %s\n", dlerror());
    return ENOEXEC;
  }
  if (dlinfo(module, RTLD_DI_TLS_MODID, &e->module_id) ||
      e->module_id <= e->highest_pad_id) {
    return ELIBBAD;
  }
  const char *names[] = {"via_desc", "via_gd", "via_ld"};
  for (int i = 0; i < 3; i++) {
    e->get[i] = symbol(module, names[i]);
  }
  e->visit = symbol(module, "visit");
#ifdef GW_CHECK_C_LOCALE
  e->locale_probe = symbol(module, "gw_locale_probe");
  e->c_locale = newlocale(LC_ALL_MASK, "C", NULL);
  if (!e->c_locale) {
    return errno;
  }
  int err = e->locale_probe(e->c_locale, 0, 800);
  if (err || errno != 800) {
    return err ? err : EPROTO;
  }
#endif

  for (int i = 0; i < THREADS; i++) {
    struct binding *b = &e->binding[i];
    b->capacity_before = dtv_capacity(b->logical);
    if (e->check(b->physical, e->module_id) != EAGAIN) {
      return EPROTO;
    }
    e->unprepared_rejections++;
    int err = prepare(b->physical, e->module_id);
    if (err) {
      return err;
    }
    if (e->check(b->physical, e->module_id)) {
      return EPROTO;
    }
    b->capacity_after = dtv_capacity(b->logical);
    e->preparations++;
  }
  return 0;
}

static int unload(struct exchange *e) {
  void *resident = dlopen(module_name(e->version), RTLD_NOLOAD | RTLD_NOW);
  if (!resident || resident != module || dlclose(resident)) {
    return EPROTO;
  }
  if (!module || dlclose(module)) {
    return EBUSY;
  }
  module = NULL;
  if (dlopen(module_name(e->version), RTLD_NOLOAD | RTLD_NOW)) {
    return EBUSY;
  }
  for (int i = 0; i < THREADS; i++) {
    if (e->check(e->binding[i].physical, e->module_id) != ENOENT) {
      return EPROTO;
    }
  }
  for (int i = 0; i < 3; i++) {
    e->get[i] = NULL;
  }
  e->visit = NULL;
#ifdef GW_CHECK_C_LOCALE
  freelocale(e->c_locale);
  e->c_locale = NULL;
  e->locale_probe = NULL;
#endif
  e->unloaded++;
  return 0;
}

static int detach(struct exchange *e) {
  for (int i = 0; i < THREADS; i++) {
    struct binding *b = &e->binding[i];
    // Host join can precede the kernel's final removal of the TID. Reap
    // still has to check ESRCH itself before releasing the Guest descriptor.
    int waits = 0;
    while (syscall(SYS_tgkill, getpid(), b->tid, 0) == 0 && waits < 2000) {
      usleep(1000);
      waits++;
    }
    if (waits) {
      fprintf(stderr, "post_join_tid_wait tid=%d polls=%d\n", b->tid, waits);
    }
    int err = reap(b->token, b->ticket);
    if (err) {
      return err;
    }
    if (munmap(b->memory, stack_size)) {
      return errno;
    }
    b->memory = NULL;
    b->token = NULL;
    b->ticket = 0;
  }
  return e->wave == WAVES - 1 ? unpin_pads(e) : 0;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    return 1;
  }
  struct exchange *e = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  allocate = symbol(RTLD_DEFAULT, "__gw_domain_alloc");
  bind = symbol(RTLD_DEFAULT, "__gw_trial_register");
  prepare = symbol(RTLD_DEFAULT, "__gw_trial_tls_prepare");
  e->prepare = prepare;
#ifdef GW_CHECK_STREAM_HEAP
  e->heap_state = symbol(RTLD_DEFAULT, "__gw_trial_heap_state");
  if (e->heap_state() != -EPERM) {
    return 5;
  }
#endif
  e->check = symbol(RTLD_DEFAULT, "__gw_trial_tls_check");
  e->self = symbol(RTLD_DEFAULT, "pthread_self");
  ticket = symbol(RTLD_DEFAULT, "__gw_trial_ticket");
  e->enter = symbol(RTLD_DEFAULT, "__gw_trial_enter");
  e->leave = symbol(RTLD_DEFAULT, "__gw_trial_leave");
  e->finish = symbol(RTLD_DEFAULT, "__gw_trial_finish");
  reap = symbol(RTLD_DEFAULT, "__gw_trial_reap");
  atomic_store(&e->ready, 1);
  for (int seq = 1;; seq++) {
    while (atomic_load(&e->command_sequence) != seq) {
      usleep(200);
    }
    switch (e->operation) {
      case ATTACH:
        e->error = attach(e);
        break;
      case LOAD:
        e->error = load(e);
        break;
      case UNLOAD:
        e->error = unload(e);
        break;
      case DETACH:
        e->error = detach(e);
        break;
      default:
        e->error = EINVAL;
        break;
    }
    atomic_store(&e->completed, seq);
  }
}
