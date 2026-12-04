#define _GNU_SOURCE
#include "borrowed_carrier.h"
#include "loader_image.h"
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/mman.h>

extern long launch_guest(unsigned long flags, void *sp, void *entry);

enum { NEW, STARTING, STARTED };

static atomic_int owner_state;

static int launch_owner(const struct gw_borrowed_owner_config *config,
                        pid_t *tid) {
  /* Match the bootstrap stack's 16-entry argv limit. */
  char *argv[16] = {(char *)config->loader_path, "--library-path",
                    (char *)config->library_path, (char *)config->program_path};
  for (size_t i = 0; i < config->argument_count; ++i) {
    if (!config->arguments[i]) {
      return EINVAL;
    }
    argv[i + 4] = (char *)config->arguments[i];
  }

  int error = gw_bootstrap_check_program(config->program_path);
  if (error) {
    return error;
  }

  struct gw_bootstrap_image image;
  error = gw_bootstrap_map_checked(config->loader_path, &image);
  if (error) {
    return error;
  }

  const size_t bytes = 2 * 1024 * 1024;
  void *stack = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    error = errno;
    munmap(image.base, image.size);
    return error;
  }

  void *sp;
  error = gw_bootstrap_stack_checked(image, stack, bytes, argv,
                                     config->argument_count + 4, &sp);
  if (!error) {
    long child = launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES |
                                  CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM,
                              sp, image.entry);
    if (child > 0) {
      if (tid) {
        *tid = (pid_t)child;
      }
      return 0;
    }
    error = child < 0 ? (int)-child : EAGAIN;
  }

  munmap(stack, bytes);
  munmap(image.base, image.size);
  return error;
}

int gw_borrowed_owner_start(const struct gw_borrowed_owner_config *config,
                            pid_t *tid) {
  if (!config || !config->loader_path || !*config->loader_path ||
      !config->library_path || !*config->library_path ||
      !config->program_path || !*config->program_path ||
      config->argument_count > 12 ||
      (config->argument_count && !config->arguments)) {
    return EINVAL;
  }

  int expected = NEW;
  if (!atomic_compare_exchange_strong(&owner_state, &expected, STARTING)) {
    return expected == STARTED ? EALREADY : EBUSY;
  }

  int error = launch_owner(config, tid);
  atomic_store(&owner_state, error ? NEW : STARTED);
  return error;
}

int gw_borrowed_carrier_retire(const struct gw_borrowed_carrier *carrier) {
  if (!carrier || !carrier->token || !carrier->ticket || !carrier->finish) {
    return EINVAL;
  }
  if (!carrier->detach) {
    return ENOTSUP;
  }

  void *token = carrier->token;
  uint64_t ticket = carrier->ticket;
  int (*detach)(void *, uint64_t) = carrier->detach;
  int error = carrier->finish(token, ticket);
  if (error) {
    return error == EBUSY || error == ESRCH ? error : EOWNERDEAD;
  }
  return detach(token, ticket) ? EOWNERDEAD : 0;
}
