#define _GNU_SOURCE
#include "session.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef GW_SNAPPY_OWNER
#include "../snappy-hotspot/owner-worker.h"
#include "../snappy-hotspot/signals/signal-broker.h"
#include "../snappy-hotspot/signals/carrier-signal-io.h"
int owner_setup(struct session *);
int owner_transfer(struct snappy_transfer *);
int owner_verify_fixed_tls(struct session *);
#endif

/* Only this real GNU thread can use its dynamic loader and manage DTVs. */
static void *mod, *stack;
static const size_t bytes = 256 * 1024;
static int (*reap)(void *, uint64_t);

#ifdef GW_SNAPPY_OWNER
static void *worker_image_ref;
static pthread_t worker_thread;

static int start_worker(struct session *p) {
  int (*start)(struct worker_sample *, pthread_t *) =
      dlsym(mod, "worker_start");
  if (!start) {
    return ENOENT;
  }
  int error = owner_worker_hooks(p);
  if (error) {
    return error;
  }

  /* The unpinned control observes logical close without executing unmapped
   * code. This independent GNU reference is released only after join. */
  if (p->worker.keep_image) {
    worker_image_ref = dlopen(p->module, RTLD_NOW | RTLD_NOLOAD);
    if (!worker_image_ref) {
      return ENOEXEC;
    }
  }
  owner_worker_scope(p->worker.keep_image ? 0 : p->worker_module);
  error = start(&p->worker, &worker_thread);
  owner_worker_scope(0);
  if (error && p->worker.async_signal) {
    embedded_signals_stop();
  }
  return error;
}

static int finish_worker(struct session *p) {
  /* Join uses resident GNU code. Logical close may have unmapped the DSO. */
  int rc = pthread_join(worker_thread, NULL);
  if (!rc && p->worker.async_signal) {
    rc = embedded_signals_stop();
  }
  if (rc || !worker_image_ref) {
    return rc;
  }

  if (dlclose(worker_image_ref)) {
    return EPROTO;
  }
  void *resident = dlopen(p->module, RTLD_NOW | RTLD_NOLOAD);
  if (resident) {
    dlclose(resident);
    return EBUSY;
  }
  return 0;
}
#endif

static int open_module(struct session *p) {
  mod = dlopen(p->module, RTLD_NOW | RTLD_LOCAL);
  if (!mod) {
    return ENOEXEC;
  }
  int (*alloc)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  uint64_t (*ticket)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  int (*prepare)(uintptr_t, size_t) =
      dlsym(RTLD_DEFAULT, "__gw_trial_tls_prepare");
  reap = dlsym(RTLD_DEFAULT, "__gw_trial_reap");
  p->enter = dlsym(RTLD_DEFAULT, "__gw_trial_enter");
  p->leave = dlsym(RTLD_DEFAULT, "__gw_trial_leave");
  p->finish = dlsym(RTLD_DEFAULT, "__gw_trial_finish");
  p->detach = dlsym(RTLD_DEFAULT, "__gw_trial_detach");
  p->self = dlsym(RTLD_DEFAULT, "pthread_self");
  p->guest_errno = dlsym(RTLD_DEFAULT, "__errno_location");
  if (!alloc || !bind || !ticket || !prepare || !reap || !p->enter ||
      !p->leave || !p->finish || !p->self || !p->guest_errno) {
    return ENOSYS;
  }

  p->errno_offset =
      (uintptr_t)p->guest_errno() - (uintptr_t)__builtin_thread_pointer();
  size_t modid = 0;
  if (dlinfo(mod, RTLD_DI_TLS_MODID, &modid) || !modid) {
    return EPROTO;
  }
  stack = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
               -1, 0);
  if (stack == MAP_FAILED) {
    return errno;
  }
  void *tp, *top;
  int err = alloc(stack, bytes, &p->token, &tp, &top);
  if (!err) {
    err = bind(p->physical, p->token, p->tid);
  }
  if (!err) {
    err = prepare(p->physical, modid);
  }
  if (err) {
    return err;
  }
  p->logical = (uintptr_t)tp;
  p->ticket = ticket(p->token);
  if (!p->ticket || p->logical == p->physical) {
    return EPROTO;
  }
  return 0;
}

static int find_entry(struct session *p) {
  p->entry = dlsym(mod, p->symbol);
  if (p->entry) {
    Dl_info info;
    struct stat wanted, actual;
    if (!dladdr(p->entry, &info) || stat(info.dli_fname, &actual) ||
        stat(p->module, &wanted) || actual.st_dev != wanted.st_dev ||
        actual.st_ino != wanted.st_ino) {
      return EPROTO;
    }
  }
  return 0;
}

static int close_module(struct session *p) {
  int err = EBUSY;
  for (int i = 0; i < 4000 && err == EBUSY; i++) {
    err = reap(p->token, p->ticket);
    if (err == EBUSY) {
      usleep(1000);
    }
  }
  if (!err && (reap(p->token, p->ticket) != ESRCH || munmap(stack, bytes) ||
               dlclose(mod))) {
    err = EPROTO;
  }
  if (!err) {
    void *resident = dlopen(p->module, RTLD_NOW | RTLD_NOLOAD);
    p->resident = resident != NULL;
    if (resident && dlclose(resident)) {
      err = EPROTO;
    }
  }
  return err;
}

int main(int argc, char **argv) {
  if (argc != 2) {
    _exit(2);
  }
  struct session *p = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
#ifdef GW_SNAPPY_OWNER
  int ready = owner_setup(p);
  if (ready) {
    atomic_store(&p->ready, -ready);
    for (;;) {
      pause();
    }
  }
#endif
  atomic_store(&p->ready, 1);
  int closed = 0, joined = 0;
  for (;;) {
    int op = atomic_exchange(&p->request, IDLE);
    if (op == IDLE) {
      usleep(500);
      continue;
    }
    int err;
    switch (op) {
      case OPEN:
        err = open_module(p);
        break;
      case FIND:
        err = find_entry(p);
        break;
      case CLOSE:
        err = close_module(p);
        closed = !err;
        break;
#ifdef GW_SNAPPY_OWNER
      case TRANSFER:
        err = owner_transfer(&p->transfer);
        break;
      case CHECK_FIXED_TLS:
        err = owner_verify_fixed_tls(p);
        break;
      case CARRIER_SIGNAL_OPEN:
        err = embedded_carrier_signal_open(p);
        break;
      case CARRIER_SIGNAL_SEND:
        err = embedded_carrier_signal_send(p);
        break;
      case CARRIER_IO_RELEASE:
        err = guest_carrier_io_send(p, 1);
        break;
      case CARRIER_SIGNAL_CLOSE:
        err = embedded_carrier_signal_close();
        break;
      case CARRIER_FAULT_OPEN:
        err = embedded_carrier_fault_open(p);
        break;
      case CARRIER_FAULT_CLOSE:
        err = embedded_carrier_fault_close();
        break;
      case WORKER_START:
        err = start_worker(p);
        break;
      case WORKER_SIGNAL:
        err = pthread_kill(worker_thread, SIGWINCH);
        break;
      case WORKER_JOIN:
        err = finish_worker(p);
        joined = !err;
        break;
#endif
      default:
        err = EINVAL;
    }
    atomic_store(&p->complete, err ? -err : 1);
    if ((err && op != CARRIER_SIGNAL_SEND && op != CARRIER_IO_RELEASE) ||
        (closed && (!p->worker_mode || joined))) {
      break;
    }
  }
  /* The disposable instrumentation process owns the GNU bootstrap image. */
  for (;;) {
    pause();
  }
}
