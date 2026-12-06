#ifndef GW_SIGNAL_QUIESCENCE_STATE_H
#define GW_SIGNAL_QUIESCENCE_STATE_H

#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

/* The existing collector serializes the probe. The signal entry may record
   a reply without the collector lock; only progress is also a futex word. */
struct gw_signal_probe {
  uint64_t cursor;
  _Atomic uint64_t pending;
  _Atomic int recipient;
  _Atomic unsigned progress;
};

enum gw_signal_probe_state {
  GW_SIGNAL_PROBE_QUIET,
  GW_SIGNAL_PROBE_RETRY,
  GW_SIGNAL_PROBE_WAIT
};

struct gw_signal_probe_sample {
  unsigned progress;
  enum gw_signal_probe_state state;
};

#pragma GCC visibility push(hidden)
uint64_t gw_signal_probe_next(struct gw_signal_probe *);
void gw_signal_probe_publish(struct gw_signal_probe *, uint64_t, int tid);
int gw_signal_probe_matches(const struct gw_signal_probe *, uint64_t);
void gw_signal_probe_ack(struct gw_signal_probe *, uint64_t, int retry);
struct gw_signal_probe_sample gw_signal_probe_sample(
    const struct gw_signal_probe *, uint64_t);
void gw_signal_probe_clear(struct gw_signal_probe *);
#pragma GCC visibility pop

_Static_assert(sizeof(struct gw_signal_probe) == 24 &&
                   offsetof(struct gw_signal_probe, progress) == 20,
               "Zig signal probe ABI");
#endif
