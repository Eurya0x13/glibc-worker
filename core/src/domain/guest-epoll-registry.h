#ifndef GW_GUEST_EPOLL_REGISTRY_H
#define GW_GUEST_EPOLL_REGISTRY_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>

/* Private POD read by the C readiness adapter. The descriptor writer lock
   protects the files and watches, except the published count. */
struct epoll_source {
  struct epoll_file *child;
  uint64_t cookie, generation, observed, revision;
  struct epoll_event event;
  int number, probe, seen, disabled;
};

struct epoll_file {
  struct epoll_file *next;
  struct epoll_source *watches;
  int64_t label;
  size_t count, capacity, cursor;
  int normal_first;
};

struct gw_epoll_registry_ops {
  int (*allocate)(size_t, void **);
  void (*unmap)(void *, size_t);
  void (*close_probe)(int);
  int (*claim_label)(int, int64_t *);
  int (*present)(const struct epoll_file *);
  int (*signal_exists)(uint64_t);
  int (*copy_event)(struct epoll_event *, const struct epoll_event *);
  int (*update_probe)(int, int, struct epoll_source *);
};

_Static_assert(sizeof(struct epoll_source) == 72 &&
                   offsetof(struct epoll_source, event) == 40 &&
                   offsetof(struct epoll_source, number) ==
                       40 + sizeof(struct epoll_event) &&
                   sizeof(struct epoll_file) == 56 &&
                   offsetof(struct epoll_file, cursor) == 40,
               "Zig epoll registry ABI");

#pragma GCC visibility push(hidden)
int gw_epoll_registry_attach(struct epoll_file **, _Atomic size_t *, int fd,
                             struct epoll_file **,
                             const struct gw_epoll_registry_ops *);
int gw_epoll_watch_change(struct epoll_file *, uint64_t *, int epfd, int op,
                          const struct epoll_source *,
                          const struct epoll_event *,
                          const struct gw_epoll_registry_ops *);
int gw_epoll_registry_reap(struct epoll_file **, _Atomic size_t *,
                           const struct gw_epoll_registry_ops *);
int gw_epoll_registry_stop(struct epoll_file **, _Atomic size_t *,
                           const struct gw_epoll_registry_ops *);
#pragma GCC visibility pop

#endif
