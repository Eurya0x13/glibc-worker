#ifndef GW_HOST_TP_PROBE_H
#define GW_HOST_TP_PROBE_H
#include "art-events/window.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum { CARRIERS = 2, HASH_BYTES = 256 * 1024, MAX_HASH_ROUNDS = 32768 };

struct carrier {
  _Atomic int announced;
  uintptr_t physical, logical, token;
  int tid;
  uint64_t ticket;
  void *allocation;
  volatile int *host_errno_addr;
  void *callback_arg;
  uintptr_t guest_tp, guest_self, guest_errno, returned_tp;
  uintptr_t cxx_tls, ie_address;
  int written_errno, final_errno;
};

struct probe {
  struct art_window window;
  _Atomic int signal_sender_done;
  struct carrier carrier[CARRIERS];
  const char *module, *snappy, *ie;
  void *fault_page, *sample, *jni_hash;
  size_t page_size, hash_size;
  uintptr_t hash_entry, libc_base;
  uint64_t expected_page, expected_sample, actual_page, actual_sample;
  int pre_fault_errno, post_fault_errno;
  intptr_t errno_offset, cxx_offset, ie_offset;
  int (*enter)(void *, uint64_t), (*leave)(void *, uint64_t),
      (*finish)(void *, uint64_t);
  _Atomic int retire, reaped;
  int (*java)(void *);
  int java_result;
  _Atomic int cancelled;
  int (*run)(struct probe *, int);
  _Atomic int ready, registered, errno_written[CARRIERS], sampling, sampled;
  char error[256];
};

static inline uintptr_t physical_tp(void) {
  uintptr_t result;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(result));
  return result;
}
#endif
