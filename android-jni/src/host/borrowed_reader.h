#ifndef GW_BORROWED_READER_H
#define GW_BORROWED_READER_H
#include "borrowed_admission.h"
#include "forward_entry.h"
#include "full_protocol.h"

/* Readers and binding publication share the same expedited writer barrier.
   Only an already registered carrier may publish without the loader lock.
   Zig retains registration, the sequentially consistent fallback, the
   writer protocol and all wakeups. */
static inline enum gw_borrowed_plan gw_borrowed_read_begin(
    struct gw_borrowed_admission *adm, struct gw_borrowed_carrier_state *carrier,
    struct fb_context *reader, int wait) {
  if (carrier->calls) {
    carrier->calls++;
    return GW_BORROWED_ENTERED;
  }
  if (__builtin_expect(!gw_binding_barrier_ready() ||
                           !atomic_load_explicit(&reader->borrowed_registered,
                                                 memory_order_relaxed),
                       0)) {
    return gw_borrowed_fast_enter(adm, carrier, GW_BORROWED_READ, wait, reader);
  }

  uint64_t epoch = atomic_load_explicit(&adm->epoch, memory_order_relaxed);
  if (__builtin_expect(!(epoch & 1), 1)) {
    atomic_store_explicit(&reader->borrowed_active, 1, memory_order_relaxed);
    atomic_signal_fence(memory_order_seq_cst);
    if (__builtin_expect(
            atomic_load_explicit(&adm->epoch, memory_order_relaxed) == epoch, 1)) {
      carrier->reader = reader;
      carrier->calls = 1;
      return GW_BORROWED_ENTERED;
    }
    gw_borrowed_withdraw(adm, reader);
  }
  return wait ? GW_BORROWED_WAIT_LOCKED : GW_BORROWED_TRY_LOCKED;
}

static inline void gw_borrowed_read_end(
    struct gw_borrowed_admission *adm, struct gw_borrowed_carrier_state *carrier) {
  if (carrier->calls > 1) {
    carrier->calls--;
    return;
  }
  if (__builtin_expect(!carrier->calls || !gw_binding_barrier_ready(), 0)) {
    gw_borrowed_leave(adm, carrier, GW_BORROWED_READ);
    return;
  }
  struct fb_context *reader = carrier->reader;
  carrier->calls = 0;
  carrier->reader = NULL;
  atomic_signal_fence(memory_order_seq_cst);
  atomic_store_explicit(&reader->borrowed_active, 0, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst);
  if (__builtin_expect(atomic_load_explicit(&adm->waiters, memory_order_relaxed),
                       0)) {
    gw_borrowed_withdraw(adm, reader);
  }
}
#endif
