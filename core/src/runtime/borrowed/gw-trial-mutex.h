/* Included only by the AArch64 prototype's NPTL mutex implementation. */
#include <atomic.h>

extern void *__gw_trial_tp(void) attribute_hidden;

static inline struct pthread *trial_mutex_self(pthread_mutex_t *mutex) {
  void *logical = __gw_trial_tp();
  if (logical != __builtin_thread_pointer() &&
      atomic_load_relaxed(&mutex->__data.__kind) != PTHREAD_MUTEX_NORMAL) {
    return NULL;
  }
  return (struct pthread *)logical - 1;
}
