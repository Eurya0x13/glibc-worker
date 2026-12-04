#define _GNU_SOURCE
#include "session.h"
#include "borrowed_carrier.h"
#include <dlfcn.h>
#include <errno.h>
#include <link.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef GW_SNAPPY_OWNER
#include "owner-worker.h"
#include "signals/carrier-signals.h"
#include "signals/carrier-signal-io.h"
int owner_setup(struct session *);
int owner_transfer(struct snappy_transfer *);
int owner_zstd_call(struct zstd_call *);
int owner_verify_fixed_tls(struct session *);
#endif

/* Only this real GNU thread can use its dynamic loader and manage DTVs. */
static void *mod;

static _Noreturn void park_owner(void) {
  /* A failed owner keeps its mappings until the app exits. Android x86_64
   * filters the legacy pause syscall. Futex is available on both ABIs. */
  unsigned idle = 0;
  for (;;) {
    syscall(SYS_futex, &idle, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
  }
}

#ifdef GW_SNAPPY_OWNER
static void *worker_image_ref;
static pthread_t worker_thread;
static void *tls_images[TLS_MODELS];

static int prepare_tls_images(struct session *p, size_t modules[TLS_MODELS]) {
  const char *const names[] = {"libtrial_tls_gd.so", "libtrial_tls_static.so",
                               "libtrial_tls_dynamic.so"};
  const char *slash = strrchr(p->ie_image, '/');
  if (!slash) {
    return EINVAL;
  }
  for (size_t i = 0; i < TLS_MODELS; ++i) {
    char path[PATH_MAX];
    int length = snprintf(path, sizeof path, "%.*s/%s",
                          (int)(slash - p->ie_image), p->ie_image, names[i]);
    if (length < 0 || (size_t)length >= sizeof path) {
      return ENAMETOOLONG;
    }
    tls_images[i] = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!tls_images[i] ||
        dlinfo(tls_images[i], RTLD_DI_TLS_MODID, &modules[i]) || !modules[i]) {
      return ENOEXEC;
    }
    p->tls[i].address = dlsym(tls_images[i], "gw_test_tls_cell");
    if (!p->tls[i].address) {
      return ENOEXEC;
    }
    p->tls[i].owner_address = p->tls[i].address();
    if (*p->tls[i].owner_address != TLS_INITIAL_VALUE) {
      return EPROTO;
    }
    *p->tls[i].owner_address = TLS_OWNER_VALUE;
  }
  return 0;
}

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
    gw_borrowed_signals_stop();
  }
  return error;
}

static int finish_worker(struct session *p) {
  /* Join uses resident GNU code. Logical close may have unmapped the DSO. */
  int rc = pthread_join(worker_thread, NULL);
  if (!rc && p->worker.async_signal) {
    rc = gw_borrowed_signals_stop();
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
    const char *message = dlerror();
    if (message) {
      snprintf(p->owner_error, sizeof p->owner_error, "%s", message);
    }
    return ENOEXEC;
  }

  size_t modules[1 + TLS_MODELS] = {0};
  if (dlinfo(mod, RTLD_DI_TLS_MODID, modules) || (!p->codec && !modules[0])) {
    return EPROTO;
  }
  size_t count = modules[0] != 0;
#ifdef GW_SNAPPY_OWNER
  if (!p->codec) {
    int prepared = prepare_tls_images(p, modules + count);
    if (prepared) {
      return prepared;
    }
    count += TLS_MODELS;
  }
#endif
  return gw_borrowed_carrier_admit(&p->carrier, p->physical, p->tid, modules,
                                   count, 256 * 1024);
}

static int find_entry(struct session *p) {
  p->entry = dlsym(mod, p->symbol);
  if (p->entry) {
    Dl_info info;
    struct link_map *wanted;
    void *actual;
    /* Zstd unlinks the extracted file after System.load returns. The link
     * map still identifies the exact image that the owner opened. */
    if (dlinfo(mod, RTLD_DI_LINKMAP, &wanted) ||
        !dladdr1(p->entry, &info, &actual, RTLD_DL_LINKMAP) ||
        actual != wanted) {
      return EPROTO;
    }
  }
  return 0;
}

static int image_at(struct dl_phdr_info *info, size_t size, void *base) {
  (void)size;
  return info->dlpi_addr == *(const ElfW(Addr) *)base;
}

static int close_module(struct session *p) {
  struct link_map *map;
  if (dlinfo(mod, RTLD_DI_LINKMAP, &map)) {
    return EPROTO;
  }
  ElfW(Addr) base = map->l_addr;

  const struct gw_borrowed_carrier retired = p->carrier;
  int err = EBUSY;
  for (int i = 0; i < 4000 && err == EBUSY; i++) {
    err = gw_borrowed_carrier_release(&p->carrier);
    if (err == EBUSY) {
      usleep(1000);
    }
  }
  if (!err &&
      (retired.reap(retired.token, retired.ticket) != ESRCH || dlclose(mod))) {
    err = EPROTO;
  }
#ifdef GW_SNAPPY_OWNER
  if (!err && !p->codec) {
    for (size_t i = 0; i < TLS_MODELS; ++i) {
      if (*p->tls[i].owner_address != TLS_OWNER_VALUE ||
          dlclose(tls_images[i])) {
        err = EPROTO;
      }
    }
  }
#endif
  if (!err) {
    mod = NULL;
    p->resident = dl_iterate_phdr(image_at, &base) != 0;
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
    park_owner();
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
        closed = 0;
        break;
      case FIND:
        err = find_entry(p);
        break;
      case CLOSE:
        err = close_module(p);
        closed = !err;
        break;
      case STOP:
        err = closed ? 0 : EBUSY;
        break;
#ifdef GW_SNAPPY_OWNER
      case TRANSFER:
        err = owner_transfer(&p->transfer);
        break;
      case ZSTD_CALL:
        err = owner_zstd_call(&p->zstd_call);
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
        op == STOP || (closed && !p->codec && (!p->worker_mode || joined))) {
      break;
    }
  }
  /* The disposable instrumentation process owns the GNU bootstrap image. */
  park_owner();
}
