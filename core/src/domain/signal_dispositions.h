#ifndef GW_SIGNAL_DISPOSITIONS_H
#define GW_SIGNAL_DISPOSITIONS_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct gw_signal_disposition {
  struct gw_signal_disposition *next;
  void *entry;
  size_t entry_size;
  uint64_t prefix_mask;
  int guarded, ordinary, exposed_context;
};

struct gw_signal_dispositions {
  struct gw_signal_disposition *live;
  struct gw_signal_disposition *frozen;
  _Atomic unsigned retained;
};

void gw_signal_dispositions_keep(struct gw_signal_dispositions *,
                                 struct gw_signal_disposition *);
struct gw_signal_disposition *gw_signal_dispositions_detach(
    struct gw_signal_dispositions *, _Atomic(struct gw_signal_disposition *) *,
    size_t, int, int, uint64_t);
struct gw_signal_disposition *gw_signal_dispositions_thaw(
    struct gw_signal_dispositions *, int);
unsigned gw_signal_dispositions_reclaim(struct gw_signal_dispositions *,
                                        struct gw_signal_disposition *, size_t,
                                        long (*)(void *, size_t));

#endif
