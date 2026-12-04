#ifndef GW_BORROWED_RECOVERY_H
#define GW_BORROWED_RECOVERY_H
#include "context-events.h"
#include <stddef.h>
#include <stdint.h>

enum { GW_BORROWED_RECOVERY_REQUESTED = -1, GW_BORROWED_RECOVERY_RESUME = -2 };

struct gw_borrowed_recovery_ops {
  int (*call)(int (*entry)(void *), void *argument);
  int (*resume)(void);
  void (*cancel)(void);
  void (*set_carrier_stack)(uintptr_t low, size_t size);
  int (*on_detached_stack)(void);
};

/* Install the GNU context hooks. A Host callback must unwind its managed
 * frames before resuming a pending transfer. The owner pins its Guest image
 * until the last recovery scope has retired. */
int gw_borrowed_recovery_install(struct gw_borrowed_recovery_ops *,
                                 gw_libc_context_hook, int (*)(void));
int gw_borrowed_recovery_active(void);
#endif
