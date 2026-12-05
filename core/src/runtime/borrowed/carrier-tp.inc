/* Isolated ARM64 prototype, included by the Guest NPTL build. */
#include <gw-carrier-slots.h>

extern struct {
  uintptr_t physical;
  uintptr_t logical;
} __gw_trial_slots[GW_TRIAL_CARRIER_SLOTS];

void *__gw_trial_tp(void) attribute_hidden;
void *__gw_trial_tp(void) {
  uintptr_t physical = (uintptr_t)__builtin_thread_pointer();

  for (size_t i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (__atomic_load_n(&__gw_trial_slots[i].physical, __ATOMIC_ACQUIRE) ==
        physical) {
      return (void *)__gw_trial_slots[i].logical;
    }
  }
  return (void *)physical;
}

/* The GNU owner is the sole writer. Publication happens after allocation. */
int __gw_trial_register(uintptr_t physical, void *token, pid_t tid);
int __gw_trial_register(uintptr_t physical, void *token, pid_t tid) {
  struct pthread *pd = token;
  if (!physical || !pd || tid <= 0 || pd->tid ||
      !(pd->flags & ATTR_FLAG_GW_DOMAIN)) {
    return EINVAL;
  }

  for (size_t i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (__gw_trial_slots[i].physical == physical) {
      return EEXIST;
    }
  }
  for (size_t i = 0; i < GW_TRIAL_CARRIER_SLOTS; i++) {
    if (!__gw_trial_slots[i].physical) {
      pd->tid = tid;
      __gw_trial_slots[i].logical = (uintptr_t)TLS_TPADJ(pd);
      __atomic_store_n(&__gw_trial_slots[i].physical, physical, __ATOMIC_RELEASE);
      return 0;
    }
  }
  return ENOSPC;
}
