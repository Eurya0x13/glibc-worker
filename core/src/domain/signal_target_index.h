#ifndef GW_SIGNAL_TARGET_INDEX_H
#define GW_SIGNAL_TARGET_INDEX_H

#include <stddef.h>
#include <stdint.h>

struct gw_signal_target;
struct gw_signal_identity;

/* The registry writer guards the view. Zig owns insertion, removal and
   mapping capacity. C may traverse the dense active targets under the lock. */
struct gw_signal_target_index {
  struct gw_signal_identity *slots;
  struct gw_signal_target **active;
  size_t capacity, occupied, count, active_capacity;
};

struct gw_signal_index_mapping {
  /* A mapping starts zeroed. Return a positive errno through error if NULL. */
  void *(*map)(size_t, int *error);
  void (*unmap)(void *, size_t);
};

#pragma GCC visibility push(hidden)
int gw_signal_index_reserve(struct gw_signal_target_index *,
                            const struct gw_signal_index_mapping *);
struct gw_signal_target *gw_signal_index_find(struct gw_signal_target_index *,
                                              uintptr_t key);
size_t gw_signal_index_insert(struct gw_signal_target_index *, uintptr_t key,
                              struct gw_signal_target *);
struct gw_signal_target *gw_signal_index_remove(struct gw_signal_target_index *,
                                                uintptr_t key, size_t position);
void gw_signal_index_destroy(struct gw_signal_target_index *,
                             const struct gw_signal_index_mapping *);
#pragma GCC visibility pop

_Static_assert(sizeof(struct gw_signal_target_index) == 48 &&
                   offsetof(struct gw_signal_target_index, count) == 32,
               "Zig target membership ABI");
#endif
