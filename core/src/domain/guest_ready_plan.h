#ifndef GW_GUEST_READY_PLAN_H
#define GW_GUEST_READY_PLAN_H

#include <poll.h>
#include <stddef.h>

struct gw_guest_fd_lease;

struct gw_ready_sets {
  void *user[3];
  unsigned long *result[3];
  size_t words, descriptors;
};

/* The lease owns all memory. A successful grow may move it; the planner
   rebinds both tables and the saved select bitmaps as one operation. */
struct gw_ready_table {
  struct pollfd *requested, *kernel;
  size_t count;
  struct gw_ready_sets sets;
};

struct gw_ready_plan_ops {
  void *(*reserve)(struct gw_guest_fd_lease *, size_t, int *error);
  int (*copy_in)(void *, const void *, size_t);
  int (*copy_out)(void *, const void *, size_t);
  int (*copy_revents)(void *, const struct pollfd *, size_t);
  size_t (*epoll_probes)(int, struct pollfd *, size_t);
};

#pragma GCC visibility push(hidden)
int gw_ready_table_prepare(struct gw_ready_table *, struct gw_guest_fd_lease *,
                           struct pollfd *user, size_t capacity, size_t extra,
                           const struct gw_ready_plan_ops *);
int gw_ready_table_result(struct gw_ready_table *, int select);
int gw_ready_table_copy(const struct gw_ready_table *, struct pollfd *user,
                        const struct gw_ready_plan_ops *);
size_t gw_ready_table_probe_count(const struct gw_ready_table *,
                                  const struct gw_ready_plan_ops *);
int gw_ready_table_wait_set(struct gw_ready_table *, size_t extra, int wake_fd,
                            size_t *count, const struct gw_ready_plan_ops *);
#pragma GCC visibility pop

_Static_assert(sizeof(unsigned long) == 8 && sizeof(struct pollfd) == 8 &&
                   offsetof(struct pollfd, revents) == 6 &&
                   sizeof(struct gw_ready_sets) == 64 &&
                   offsetof(struct gw_ready_table, sets) == 24 &&
                   sizeof(struct gw_ready_table) == 88,
               "Zig readiness planner ABI");
_Static_assert(POLLWRNORM == 0x100 && POLLWRBAND == 0x200,
               "Linux write readiness flag ABI");
#endif
