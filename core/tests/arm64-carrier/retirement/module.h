#ifndef GW_TRIAL_DTOR_SAMPLE
#define GW_TRIAL_DTOR_SAMPLE
#include <stdint.h>

struct sample {
  uintptr_t physical, host_key_value;
  void *token;
  uint64_t ticket;
  int tid, key, high_key, clear_key, sequence, key_calls, high_key_calls;
  int invalid, poison, check_high_keys;
  int heap_before_finish, heap_after_finish;
  int check_compat, compat_calls;
  void *test_locale;
  int (*heap_state)(void);
  int (*enter)(void *, uint64_t);
  int (*leave)(void *, uint64_t);
  int (*finish)(void *, uint64_t);
};
#endif
