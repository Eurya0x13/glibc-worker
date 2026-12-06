#ifndef GW_NONLOCAL_STATE_H
#define GW_NONLOCAL_STATE_H

#include "nonlocal.h"

enum { GW_CONTEXT_CAPTURE = 3, GW_SWAP_CAPTURE, GW_CAPTURE_COUNT };

struct gw_nonlocal_checkpoint {
  const void *buffer;
  struct gw_nonlocal_scope *scope;
  struct gw_nonlocal_checkpoint *next;
  struct gw_nonlocal_checkpoint *volatile *owner_link;
  uint64_t generation;
  uintptr_t sp, pc;
  unsigned kind;
  sig_atomic_t guarded;
};

void gw_nonlocal_state_enter(struct gw_nonlocal_scope *, size_t);
void gw_nonlocal_state_leave(struct gw_nonlocal_scope *, size_t);
struct gw_nonlocal_scope *gw_nonlocal_state_current(void);
int gw_nonlocal_state_select(struct gw_nonlocal_scope *,
                             struct gw_nonlocal_scope *, size_t);
int gw_nonlocal_state_finish(void);
void gw_nonlocal_state_capture(void *, unsigned, uintptr_t, uintptr_t, size_t);
const struct gw_nonlocal_checkpoint *gw_nonlocal_state_lookup(const void *);
const struct gw_nonlocal_checkpoint *gw_nonlocal_state_context(const void *,
                                                               uintptr_t,
                                                               uintptr_t,
                                                               size_t);
int gw_nonlocal_state_reachable(const struct gw_nonlocal_scope *, size_t);
int gw_nonlocal_state_live(const struct gw_nonlocal_checkpoint *, size_t);
int gw_nonlocal_state_pending(void);
void gw_nonlocal_state_suspend(struct gw_nonlocal_transfer *);
void gw_nonlocal_state_restore(const struct gw_nonlocal_transfer *);
int gw_nonlocal_state_take(struct gw_nonlocal_transfer *, size_t);

#endif
