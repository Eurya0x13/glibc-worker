#define _GNU_SOURCE
#include "shared.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* Only the real GNU initial thread loads DSOs or allocates logical carriers.
 * It remains pinned for the lifetime of this disposable app process. */
int main(int argc, char **argv) {
  if (argc != 2) {
    _exit(2);
  }
  struct guest_probe *p = (void *)(uintptr_t)strtoull(argv[1], NULL, 16);
  void *module = dlopen(p->module, RTLD_NOW | RTLD_LOCAL);
  int (*allocate)(void *, size_t, void **, void **, void **) =
      dlsym(RTLD_DEFAULT, "__gw_domain_alloc");
  int (*bind)(uintptr_t, void *, int) =
      dlsym(RTLD_DEFAULT, "__gw_trial_register");
  uint64_t (*ticket)(void *) = dlsym(RTLD_DEFAULT, "__gw_trial_ticket");
  int (*reap)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "__gw_trial_reap");
  p->enter = dlsym(RTLD_DEFAULT, "__gw_trial_enter");
  p->leave = dlsym(RTLD_DEFAULT, "__gw_trial_leave");
  p->finish_carrier = dlsym(RTLD_DEFAULT, "__gw_trial_finish");
  p->guest_self = dlsym(RTLD_DEFAULT, "pthread_self");
  p->guest_errno = dlsym(RTLD_DEFAULT, "__errno_location");
  if (module) {
    p->jni_hash = dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64BB");
  }
  if (p->stream && module) {
    p->stream_init =
        dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1init");
    p->stream_update =
        dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1update");
    p->stream_digest =
        dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1digest");
    p->stream_free =
        dlsym(module, "Java_net_jpountz_xxhash_XXHashJNI_XXH64_1free");
    p->heap_state = dlsym(RTLD_DEFAULT, "__gw_trial_heap_state");
    if (!p->stream_init || !p->stream_update || !p->stream_digest ||
        !p->stream_free || !p->heap_state || p->heap_state() != -EPERM) {
      snprintf(p->error, sizeof p->error,
               "GNU stream JNI exports or allocator missing");
      goto failure;
    }
  }
  if (!p->jni_hash || !allocate || !bind || !ticket || !p->enter || !p->leave ||
      !reap || !p->finish_carrier || !p->guest_self || !p->guest_errno) {
    snprintf(p->error, sizeof p->error,
             "GNU exports or original LZ4 module missing");
    goto failure;
  }

  p->errno_offset = (intptr_t)((uintptr_t)p->guest_errno() - physical_tp());
  size_t size = 256 * 1024;
  void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  void *logical, *top;
  if (memory == MAP_FAILED ||
      allocate(memory, size, &p->token, &logical, &top) ||
      bind(p->physical, p->token, p->tid) || !(p->ticket = ticket(p->token))) {
    snprintf(p->error, sizeof p->error, "GNU carrier admission");
    goto failure;
  }
  p->logical = (uintptr_t)logical;
  atomic_store(&p->ready, 1);
  while (!atomic_load(&p->retire)) {
    usleep(1000);
  }

  int rc = EBUSY;
  for (int i = 0; i < 3000 && rc == EBUSY; i++) {
    rc = reap(p->token, p->ticket);
    if (rc == EBUSY) {
      usleep(1000);
    }
  }
  if (!rc && munmap(memory, size)) {
    rc = errno;
  }
  atomic_store(&p->reaped, rc ? -rc : 1);
  for (;;) {
    pause();
  }

failure:
  atomic_store(&p->ready, -1);
  for (;;) {
    pause();
  }
}
