#define _GNU_SOURCE
#include "carrier-lifecycle.h"
#include <dlfcn.h>
#include <errno.h>
#include <unistd.h>

static void *image;

static void run_destructor(void *opaque) {
  struct catalog_carrier *trial = opaque;
  int valid =
      gettid() == trial->tid && pthread_self() == (pthread_t)trial->lease.token;
  atomic_fetch_add(&trial->destructors, valid ? 1 : -100);
}

static const char *library_path(const struct catalog_carrier *trial) {
  return trial->library ? "./zstd.so" : "./lz4.so";
}

static int admit(struct catalog_carrier *trial) {
  const size_t invalid_module = 0;
  if (gw_borrowed_carrier_admit(&trial->lease, trial->physical, trial->tid,
                                &invalid_module, 1, 256 * 1024) != EINVAL) {
    return EPROTO;
  }

  const char *path = library_path(trial);
  image = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  if (!image) {
    return ENOEXEC;
  }

  size_t module = 0;
  trial->hash = trial->library ? NULL : dlsym(image, "XXH64");
  trial->compress_bound =
      trial->library
          ? dlsym(image, "Java_com_github_luben_zstd_Zstd_compressBound")
          : NULL;
  if ((!trial->hash && !trial->compress_bound) ||
      dlinfo(image, RTLD_DI_TLS_MODID, &module)) {
    return EPROTO;
  }

  trial->setspecific = dlsym(RTLD_DEFAULT, "pthread_setspecific");
  if (!trial->setspecific || pthread_key_create(&trial->key, run_destructor)) {
    return EPROTO;
  }

  int error =
      gw_borrowed_carrier_admit(&trial->lease, trial->physical, trial->tid,
                                &module, module != 0, 256 * 1024);
  if (error) {
    return error;
  }

  return gw_borrowed_carrier_admit(&trial->lease, trial->physical, trial->tid,
                                   &module, module != 0, 256 * 1024) == EBUSY
             ? 0
             : EPROTO;
}

static int release(struct catalog_carrier *trial) {
  int error = gw_borrowed_carrier_release(&trial->lease);
  if (error) {
    return error;
  }

  if (pthread_key_delete(trial->key) || dlclose(image)) {
    return EPROTO;
  }
  void *resident = dlopen(library_path(trial), RTLD_NOW | RTLD_NOLOAD);
  if (resident) {
    dlclose(resident);
    return EBUSY;
  }
  image = NULL;
  return 0;
}

_Noreturn void catalog_carrier_owner(struct catalog_carrier *trial) {
  atomic_store(&trial->reply, 1);
  for (;;) {
    int command = atomic_exchange(&trial->command, WAIT);
    if (command == WAIT) {
      usleep(500);
      continue;
    }
    int error = command == ADMIT ? admit(trial) : release(trial);
    atomic_store(&trial->reply, error ? -error : 1);
  }
}
