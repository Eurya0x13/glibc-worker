#ifndef GW_GUEST_FD_LEASE_INTERNAL_H
#define GW_GUEST_FD_LEASE_INTERNAL_H

#include <stddef.h>
#include "guest-fd-lease.h"

struct gw_fd_lease_ops {
  int (*allocate)(size_t, void **);
  void (*unmap)(void *, size_t);
  int (*duplicate)(int);
  const void *(*scope)(void);
  void (*disarm)(struct gw_signal_target *);
  void (*close_owned)(struct gw_guest_fd_lease *);
};

enum gw_fd_lease_selection {
  GW_FD_LEASE_UNWIND,
  GW_FD_LEASE_CONTEXT,
  GW_FD_LEASE_SCOPE,
  GW_FD_LEASE_TARGET,
};

_Static_assert(sizeof(struct gw_guest_fd_lease) == 64 &&
                   offsetof(struct gw_guest_fd_lease, scope) == 16 &&
                   offsetof(struct gw_guest_fd_lease, storage) == 32 &&
                   offsetof(struct gw_guest_fd_lease, stack) == 48 &&
                   offsetof(struct gw_guest_fd_lease, fd) == 56,
               "Zig descriptor lease ABI");

#pragma GCC visibility push(hidden)
int gw_fd_lease_create(struct gw_guest_fd_lease **head,
                       struct gw_guest_fd_lease **out,
                       struct gw_signal_target *, int, uintptr_t,
                       const struct gw_fd_lease_ops *);
void *gw_fd_lease_grow(struct gw_guest_fd_lease *, size_t,
                       const struct gw_fd_lease_ops *);
void gw_fd_lease_detach(struct gw_guest_fd_lease **head,
                        struct gw_guest_fd_lease **out,
                        const struct gw_fd_lease_ops *);
void gw_fd_lease_reclaim(struct gw_guest_fd_lease **head,
                         enum gw_fd_lease_selection,
                         const void *scope_or_target, uintptr_t destination,
                         uintptr_t origin, size_t size,
                         const struct gw_fd_lease_ops *);
#pragma GCC visibility pop

#endif
