#define _GNU_SOURCE
#include "carrier-lifecycle.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static _Atomic int result;
static struct catalog_carrier trial;
static _Thread_local volatile int host_state = 37;

int main(int argc, char **arguments) {
  if (argc != 2) {
    return 2;
  }

  int lifecycle = !strcmp(arguments[1], "carrier-lifecycle");
  int fixed_tls = !strcmp(arguments[1], "fixed-tls");
  char shared[32];
  snprintf(shared, sizeof shared, "%lx",
           (unsigned long)(lifecycle ? (void *)&trial : (void *)&result));
  const char *owner_args[] = {arguments[1], shared};
  struct gw_borrowed_owner_config config = {
      .loader_path = "./absent-loader.so",
      .library_path = ".",
      .program_path = "./catalog-guest",
      .arguments = owner_args,
      .argument_count = 2,
  };

  uintptr_t host_tp = (uintptr_t)__builtin_thread_pointer();
  pid_t owner = 0;
  if (gw_borrowed_owner_start(&config, &owner) != ENOENT || owner) {
    return 2;
  }

  config.loader_path = GW_CATALOG_LOADER;
  config.program_path = "./absent-owner";
  if (gw_borrowed_owner_start(&config, &owner) != ENOENT || owner) {
    return 2;
  }

  config.program_path = fixed_tls ? "./fixed-tls.so" : "./lz4.so";
  if (gw_borrowed_owner_start(&config, &owner) != ENOEXEC || owner) {
    return 2;
  }

  config.program_path = "./catalog-guest";
  if (gw_borrowed_owner_start(&config, &owner) || owner <= 0 ||
      owner == gettid() || gw_borrowed_owner_start(&config, NULL) != EALREADY) {
    return 2;
  }

  for (int n = 0; n < 30000; ++n) {
    int status = atomic_load(lifecycle ? &trial.reply : &result);
    if (status) {
      if (status != 1 || (lifecycle && !catalog_carrier_host(&trial)) ||
          host_state != 37 ||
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
