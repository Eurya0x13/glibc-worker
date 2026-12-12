#ifndef GW_DLOPEN_SCOPE_PLAN_H
#define GW_DLOPEN_SCOPE_PLAN_H
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* An immutable address calculation for a bound method, never an admission
   decision. The registry's lifetime words do not move across generations.
   Neither a lease nor a pointer into a thread node is shared across threads.
   The opaque thread node comes from gw_dlopen_scope_enter_cached. */
struct gw_dlopen_scope_plan {
  const _Atomic uint64_t *lifetime;
  uint64_t live;
  size_t lease_offset;
};

void gw_dlopen_prepare_scope(uint64_t, struct gw_dlopen_scope_plan *);
void gw_dlopen_scope_notify_close(void);

/* Only use the relaxed reader protocol when the loader registered the
   expedited writer barrier. Initialization, overflow and first use still
   go through the registry. A zero return leaves no outstanding lease. */
static inline _Atomic uint64_t *gw_dlopen_try_scope(
    const struct gw_dlopen_scope_plan *plan, void *node,
    const _Atomic uint8_t *quarantined) {
  if (!node || !quarantined || !plan->lifetime) return NULL;
  _Atomic uint64_t *lease =
      (_Atomic uint64_t *)((char *)node + plan->lease_offset);
  uint64_t current = atomic_load_explicit(lease, memory_order_relaxed);
  if (atomic_load_explicit(plan->lifetime, memory_order_relaxed) != plan->live ||
      atomic_load_explicit(quarantined, memory_order_relaxed)) return NULL;
  if (current) {
    if ((uint32_t)current != (uint32_t)plan->live ||
        (current >> 32) >= INT32_MAX) return NULL;
    atomic_store_explicit(lease, current + (UINT64_C(1) << 32),
                          memory_order_relaxed);
    return lease;
  }
  atomic_store_explicit(lease, plan->live, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst);
  uint64_t after = atomic_load_explicit(plan->lifetime, memory_order_relaxed);
  if (after == plan->live &&
      !atomic_load_explicit(quarantined, memory_order_relaxed)) return lease;
  atomic_store_explicit(lease, 0, memory_order_seq_cst);
  if (after & (UINT64_C(1) << 33)) gw_dlopen_scope_notify_close();
  return NULL;
}

/* Pair exactly once on the originating thread. Keep the outer execution
   visible when a Java callback re-enters the same module. */
static inline void gw_dlopen_end_scope(const struct gw_dlopen_scope_plan *plan,
                                       _Atomic uint64_t *lease) {
  uint64_t current = atomic_load_explicit(lease, memory_order_relaxed);
  if (current != plan->live) {
    atomic_store_explicit(lease, current - (UINT64_C(1) << 32),
                          memory_order_relaxed);
    return;
  }
  atomic_signal_fence(memory_order_seq_cst);
  atomic_store_explicit(lease, 0, memory_order_relaxed);
  atomic_signal_fence(memory_order_seq_cst);
  if (atomic_load_explicit(plan->lifetime, memory_order_relaxed) &
      (UINT64_C(1) << 33)) {
    atomic_store_explicit(lease, 0, memory_order_seq_cst);
    gw_dlopen_scope_notify_close();
  }
}
#endif
