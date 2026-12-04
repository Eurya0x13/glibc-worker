#ifndef GW_ROUTE_RUNTIME_FIXTURE_H
#define GW_ROUTE_RUNTIME_FIXTURE_H

#include "domain_context.h"
#include <sys/types.h>

enum route_op { ROUTE_OPEN, ROUTE_FIND, ROUTE_CALL, ROUTE_CLOSE };

struct route_exchange {
  struct domain host, guest;
  void (*swap)(struct domain *, struct domain *);
  enum route_op op;
  const char *request, *image, *helper_path, *math_path, *libc_path;
  void *host_libc, *host_entry;
  pid_t tid;
  int found;
  double value;
};

#endif
