#ifndef GW_BORROWED_PLATFORM_H
#define GW_BORROWED_PLATFORM_H

#include "domain_context.h"
#include <stdint.h>

struct gw_borrowed_host_stack {
  uintptr_t low, high, alternate_low, alternate_high;
};

int gw_borrowed_platform_install(void);
int gw_borrowed_platform_verify(void);
int gw_borrowed_platform_restore(void);
int gw_borrowed_platform_stack(struct gw_borrowed_host_stack *);
int gw_borrowed_platform_signal_x18(uintptr_t *);

/* The SDK serializes borrowed execution. Host callbacks may reenter after the
 * previous switch has returned. Both domain records remain pinned. */
void gw_borrowed_platform_swap(struct domain *host, struct domain *guest,
                               const struct gw_borrowed_host_stack *);

#endif
