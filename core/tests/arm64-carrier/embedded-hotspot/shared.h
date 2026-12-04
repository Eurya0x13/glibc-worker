#ifndef GW_DUAL_VM_SHARED_H
#define GW_DUAL_VM_SHARED_H
#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>

struct guest_probe {
  _Atomic int ready;
  _Atomic int retire;
  _Atomic int reaped;
  uintptr_t physical;
  int tid;
  char module[PATH_MAX];
  char error[192];
  void *jni_hash;
  int stream;
  void *stream_init, *stream_update, *stream_digest, *stream_free;
  int (*heap_state)(void);
  void *token;
  uintptr_t logical;
  intptr_t errno_offset;
  uint64_t ticket;
  int (*enter)(void *, uint64_t);
  int (*leave)(void *, uint64_t);
  int (*finish_carrier)(void *, uint64_t);
  uintptr_t (*guest_self)(void);
  int *(*guest_errno)(void);
};

static inline uintptr_t physical_tp(void) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  return tp;
}
#endif
