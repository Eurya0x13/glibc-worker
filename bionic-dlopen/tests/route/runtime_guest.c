#define _GNU_SOURCE
#include "runtime.h"
#include <assert.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static void *provider(void *symbol, const char *expected) {
  Dl_info info;
  struct stat wanted, actual;
  assert(symbol && dladdr(symbol, &info));
  assert(!stat(expected, &wanted) && !stat(info.dli_fname, &actual));
  assert(wanted.st_dev == actual.st_dev && wanted.st_ino == actual.st_ino);
  return info.dli_fbase;
}

static void unloaded(const struct route_exchange *x) {
  assert(!dlopen(x->image, RTLD_NOLOAD | RTLD_NOW));
  assert(!dlopen(x->helper_path, RTLD_NOLOAD | RTLD_NOW));
  assert(!dlopen(x->math_path, RTLD_NOLOAD | RTLD_NOW));
}

int main(int argc, char **argv) {
  assert(argc == 2);
  struct route_exchange *x = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  assert(gettid() == x->tid);
  assert(provider(dlsym(RTLD_DEFAULT, "dlopen"), x->libc_path) != x->host_libc);
  unloaded(x);

  void *module = NULL;
  double (*entry)(double) = NULL;
  for (;;) {
    x->swap(&x->guest, &x->host);
    switch (x->op) {
      case ROUTE_OPEN:
        assert(!module);
        module = dlopen(x->request, RTLD_NOW | RTLD_LOCAL);
        assert(module);
        provider(dlsym(module, "gw_route_helper"), x->helper_path);
        provider(dlsym(module, "cos"), x->math_path);
        break;
      case ROUTE_FIND:
        assert(module);
        entry = dlsym(module, x->request);
        x->found = entry != NULL;
        if (entry) {
          provider((void *)entry, x->image);
          assert((void *)entry != x->host_entry);
        }
        break;
      case ROUTE_CALL:
        assert(module && entry);
        x->value = entry(x->value);
        break;
      case ROUTE_CLOSE:
        assert(module && !dlclose(module));
        entry = NULL;
        module = NULL;
        unloaded(x);
        break;
    }
  }
}
