#define _GNU_SOURCE
#include "session.h"
#include "owner-recovery.h"
#include <dlfcn.h>
#include <errno.h>

int embedded_recovery_prepare(struct recovery_endpoint *endpoint,
                              const char *image, gw_libc_context_hook policy,
                              int (*handling)(void)) {
  void *module = dlopen(image, RTLD_LOCAL | RTLD_NOW);
  if (!module) {
    return ENOEXEC;
  }
  void *outer = dlsym(module, "Java_probe_snappy_RecoveryWindow_runNative");
  void *inner = dlsym(module, "Java_probe_snappy_RecoveryWindow_request");
  if (!outer || !inner) {
    dlclose(module);
    return ENOEXEC;
  }

  int error = gw_borrowed_recovery_install(&endpoint->ops, policy, handling);
  if (error) {
    dlclose(module);
    return error;
  }

  endpoint->image = module;
  endpoint->outer = outer;
  endpoint->inner = inner;
  return 0;
}

int embedded_recovery_finish(struct recovery_endpoint *endpoint) {
  if (!endpoint->image) {
    return 0;
  }
  if (gw_borrowed_recovery_active()) {
    return EBUSY;
  }
  if (dlclose(endpoint->image)) {
    return EPROTO;
  }
  *endpoint = (struct recovery_endpoint){0};
  return 0;
}
