#ifndef GW_SIGNAL_REGISTRY_H
#define GW_SIGNAL_REGISTRY_H

#include "signals.h"

_Static_assert(offsetof(struct signal_slot, tid) == 24 && sizeof(long) == 8 &&
                   _Alignof(struct signal_slot) == 8,
               "Zig recipient prefix ABI");

#pragma GCC visibility push(hidden)
struct signal_slot *gw_signal_registry_claim(size_t slot_size);
void gw_signal_registry_release(struct signal_slot *, size_t slot_size);
struct signal_slot *gw_signal_registry_lookup(long tid, uintptr_t tp,
                                              size_t slot_size);
int gw_signal_registry_guest_enter(long tid, uintptr_t tp, size_t slot_size);
int gw_signal_registry_guest_leave(long tid, uintptr_t tp, size_t slot_size);
#pragma GCC visibility pop

#endif
