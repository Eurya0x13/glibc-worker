#ifndef GW_TRIAL_INTEGRATION_PROTOCOL_H
#define GW_TRIAL_INTEGRATION_PROTOCOL_H
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>

enum { THREADS = 2, WAVES = 8, VERSIONS = 2 };

#define GW_TRIAL_PAD_MODULES 24

enum operation { ATTACH = 1, LOAD, UNLOAD, DETACH };

struct binding {
  uintptr_t physical, logical;
  void *token, *memory;
  int tid;
  uint64_t ticket;
  unsigned int locale_calls;
  uintptr_t last_address;
  size_t attached_capacity, capacity_before, capacity_after;
#ifdef GW_CHECK_STREAM_HEAP
  int fresh, ready, retired;
#endif
};

struct exchange {
  _Atomic int ready, command_sequence, completed;
  enum operation operation;
  int wave, version, error;
  struct binding binding[THREADS];
  size_t module_id;
  size_t highest_pad_id;
  int pads_opened, pads_closed;
  unsigned char *(*get[3])(void);
  int (*check)(uintptr_t, size_t), (*prepare)(uintptr_t, size_t);
  int (*visit)(void (*)(void));
#ifdef GW_CHECK_STREAM_HEAP
  int (*heap_state)(void);
#endif
  void *c_locale;
  int (*locale_probe)(void *, int, int);
  uintptr_t (*self)(void);
  int (*enter)(void *, uint64_t), (*leave)(void *, uint64_t),
      (*finish)(void *, uint64_t);
  int unprepared_rejections, preparations, unloaded;
};

static inline uintptr_t hardware_tp(void) {
  uintptr_t tp;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
  return tp;
}
#endif
