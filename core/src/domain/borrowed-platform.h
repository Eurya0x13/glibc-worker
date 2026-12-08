#ifndef GW_BORROWED_PLATFORM_H
#define GW_BORROWED_PLATFORM_H

#include "domain_context.h"
#include <stdint.h>

struct gw_borrowed_host_stack {
  uintptr_t low, high, alternate_low, alternate_high;
  struct platform_carrier *carrier;
};

int gw_borrowed_platform_install(void);
int gw_borrowed_platform_verify(void);
int gw_borrowed_platform_error(void);
const int *gw_borrowed_platform_error_ptr(void);
uintptr_t *gw_borrowed_platform_tp_slot(struct domain *host,
                                        const struct gw_borrowed_host_stack *);
int gw_borrowed_platform_restore(void);
int gw_borrowed_platform_stack(struct gw_borrowed_host_stack *);
void gw_borrowed_platform_release(struct gw_borrowed_host_stack *);
int gw_borrowed_platform_signal_x18(uintptr_t *);

/* The current stack and both domain records remain pinned during the switch.
 * Host callbacks may reenter after the previous switch returns. */
void gw_borrowed_platform_swap(struct domain *host, struct domain *guest,
                               const struct gw_borrowed_host_stack *);
uintptr_t gw_borrowed_platform_enter(struct domain *host,
                                     const struct gw_borrowed_host_stack *);
void gw_borrowed_platform_leave(const struct gw_borrowed_host_stack *,
                                uintptr_t previous);

#endif
