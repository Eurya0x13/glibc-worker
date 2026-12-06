#define _GNU_SOURCE
#include "signal-deferred.h"
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>

int gw_signal_deferred_init(struct gw_signal_deferred *deferred,
                            const int *notifications) {
  /* The owning libc decides which real-time numbers it reserves. */
  uint64_t used = 0;
  for (int i = 0; i < GW_SIGNAL_FAULT_LANES; ++i) {
    int number = notifications[i];
    if (number < SIGRTMIN || number > SIGRTMAX ||
        (used & (UINT64_C(1) << (number - 1)))) {
      return EINVAL;
    }
    used |= UINT64_C(1) << (number - 1);
  }

  pid_t process = getpid();
  pid_t recipient = (pid_t)syscall(SYS_gettid);
  gw_signal_deferred_setup(deferred, notifications, process, recipient);
  return 0;
}

int gw_signal_deferred_promote(struct gw_signal_deferred *deferred,
                               uint64_t eligible) {
  int kernel_error;
  int result =
      gw_signal_deferred_promote_raw(deferred, eligible, &kernel_error);
  if (kernel_error) {
    errno = kernel_error;
  }
  return result;
}
