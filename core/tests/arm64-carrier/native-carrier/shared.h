#ifndef GW_SHADOW_P0_H
#define GW_SHADOW_P0_H
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct cell {
  int value;
  volatile sig_atomic_t seen, handler_mask;
  _Atomic uintptr_t handler_sp;
};

struct carrier {
  _Atomic int ready;
  int index, tid, status, observed_host, observed_guest, observed_signal,
      on_altstack;
  uintptr_t physical, logical, token, address, host_address;
};

struct shared {
  struct carrier c[2];
  _Atomic int phase, carrier_go, registers_done, exercise_done, written[2];
  int guarded;
  struct cell *(*cell)(void);
  uintptr_t (*guest_self)(void);
  intptr_t offset;
  uintptr_t owner_tp;
  int dynamic, close_ok, guards_ok;
};

static inline uintptr_t physical(void) {
  uintptr_t result;
  __asm__ volatile("mrs %0, tpidr_el0" : "=r"(result));
  return result;
}
#endif
