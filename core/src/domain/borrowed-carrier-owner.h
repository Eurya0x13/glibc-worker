#ifndef GW_BORROWED_CARRIER_OWNER_H
#define GW_BORROWED_CARRIER_OWNER_H
#include <stddef.h>
#include <stdint.h>

struct gw_borrowed_carrier {
  void *token, *storage;
  size_t size;
  uintptr_t tp, errno_offset;
  uint64_t ticket;
  int (*enter)(void *, uint64_t);
  int (*leave)(void *, uint64_t);
  int (*finish)(void *, uint64_t);
  int (*detach)(void *, uint64_t);
  int (*reap)(void *, uint64_t);
  uintptr_t (*self)(void);
  int *(*errno_slot)(void);
};

/* Called by the GNU owner with the target images pinned and the carrier
 * quiescent. Once admitted, the caller owns scheduling and signal retirement.
 * EOWNERDEAD retains allocations whose lifetime cannot be proven. */
int gw_borrowed_carrier_admit(struct gw_borrowed_carrier *, uintptr_t physical,
                              int tid, const size_t *modules, size_t count,
                              size_t stack_size);
int gw_borrowed_carrier_release(struct gw_borrowed_carrier *);
#endif
