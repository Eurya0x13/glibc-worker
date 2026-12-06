#include "signal_registry.h"

#define TLS_FREE __attribute__((no_stack_protector))

TLS_FREE struct signal_slot *signal_dynamic_lookup(long tid, uintptr_t tp) {
  return gw_signal_registry_lookup(tid, tp, sizeof(struct signal_slot));
}

struct signal_slot *signal_acquire(struct exchange *e) {
  struct signal_slot *slot = gw_signal_registry_claim(sizeof *slot);
  if (!slot) {
    return NULL;
  }

  atomic_store(&slot->failures, 0);
  atomic_store(&slot->signals, 0);
  atomic_store(&slot->faults, 0);
  if (signal_try_register(slot, e)) {
    gw_signal_registry_release(slot, sizeof *slot);
    return NULL;
  }

  publish_recipient(slot);
  return slot;
}

void signal_release(struct signal_slot *slot) {
  signal_unregister(slot);
  if (atomic_load(&slot->failures)) {
    _exit(98);
  }
  gw_signal_registry_release(slot, sizeof *slot);
}

/* Called by patched Guest NPTL with all application signals blocked, before
 * entering user code and after TLS destructors on exit. No Host libc calls. */
TLS_FREE void signal_guest_lifecycle(int entering) {
  long tid = gw_raw3(SYS_gettid, 0, 0, 0);
  uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
  size_t slot_size = sizeof(struct signal_slot);
  int recorded = entering ? gw_signal_registry_guest_enter(tid, tp, slot_size)
                          : gw_signal_registry_guest_leave(tid, tp, slot_size);
  if (!recorded) {
    gw_raw3(SYS_exit_group, 98, 0, 0);
    __builtin_unreachable();
  }
}

#undef TLS_FREE
