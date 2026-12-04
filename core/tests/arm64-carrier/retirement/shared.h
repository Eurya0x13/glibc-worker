#ifndef GW_TRIAL_LIFE_SHARED
#define GW_TRIAL_LIFE_SHARED
#include "module.h"
#include <stdatomic.h>

enum { WAVES = 12, WIDTH = 2 };

struct suite {
  struct sample calls[WAVES][WIDTH];
  _Atomic int ready[WAVES], bound, drained[WAVES], live_checked, joined, done;
  int poison, check_high_keys, check_compat;
  int (*run)(struct sample *);
};
#endif
