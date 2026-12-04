#define _GNU_SOURCE
#include "loader_image.h"
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

extern long launch_guest(unsigned long, void *, void *);
static _Atomic int result;
static _Thread_local volatile int host_state = 37;

int main(int argc, char **arguments) {
  if (argc != 2) {
    return 2;
  }

  struct gw_bootstrap_image image;
  if (gw_bootstrap_map_checked("./ld-linux-aarch64.so.1", &image)) {
    return 2;
  }

  size_t bytes = 2 * 1024 * 1024;
  void *stack = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (stack == MAP_FAILED) {
    return 2;
  }

  char shared[32];
  snprintf(shared, sizeof shared, "%lx", (unsigned long)&result);
  char *argv[] = {"./ld-linux-aarch64.so.1", "--library-path", ".",
                  "./catalog-guest",         arguments[1],     shared};
  void *sp;
  if (gw_bootstrap_stack_checked(image, stack, bytes, argv, 6, &sp)) {
    return 2;
  }

  uintptr_t host_tp = (uintptr_t)__builtin_thread_pointer();
  if (launch_guest(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND |
                       CLONE_THREAD | CLONE_SYSVSEM,
                   sp, image.entry) <= 0) {
    return 2;
  }

  for (int n = 0; n < 30000; ++n) {
    int status = atomic_load(&result);
    if (status) {
      if (status != 1 || host_state != 37 ||
          (uintptr_t)__builtin_thread_pointer() != host_tp) {
        return 3;
      }
      printf("CATALOG %s PASS pid=%d host_tls=37\n", arguments[1], getpid());
      return 0;
    }
    usleep(1000);
  }
  fprintf(stderr, "Exhausted wait for GNU catalog case %s\n", arguments[1]);
  return 4;
}
