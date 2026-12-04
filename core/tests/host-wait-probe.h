#ifndef GW_HOST_WAIT_PROBE_H
#define GW_HOST_WAIT_PROBE_H
#include <stdatomic.h>

enum { HOST_WAIT_HANDLER_NS = 70000000 };

struct host_wait_probe {
  _Atomic int *entered, *hidden;
  int (*notify)(void *);
  void *opaque;
};

struct host_wait_report {
  unsigned cases, hidden, visible, readiness;
};

enum { HOST_WAIT_PROBE_CASES = 22 };

int host_wait_probe_await_syscall(int tid, long number);
int host_wait_probe_run(const struct host_wait_probe *,
                        struct host_wait_report *);

#endif
