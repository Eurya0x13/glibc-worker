#ifndef GW_RETIREMENT_H
#define GW_RETIREMENT_H
#include <stdint.h>

struct gw_loader_error;

enum gw_retirement_outcome {
  GW_RETIREMENT_QUEUED,
  GW_RETIREMENT_REJECTED,
  GW_RETIREMENT_STOPPED,
  GW_RETIREMENT_START_FAILED,
};

#pragma GCC visibility push(hidden)
void gw_retirement_mark_worker(void);
int gw_retirement_is_worker(void);
enum gw_retirement_outcome gw_retirement_enqueue(
    uint64_t, struct gw_loader_error *,
    int (*)(uint64_t, struct gw_loader_error *), void *(*)(void *), int *);
int gw_retirement_stop(void);
#pragma GCC visibility pop
#endif
